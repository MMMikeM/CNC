# Building the firmware

What gets built, from what, and how. Setting the machine up with the result is
`../RUNBOOK.md`.

## What the build is

grblHAL for the BTT Scylla V1.0, built from dresco's STM32H7xx driver at the commit
pinned in `upstream.lock` (root repo plus 15 submodules: grblHAL core, the spindle,
motor, misc, SD card and networking plugins, the Trinamic library). Three files of
ours are laid over it:

| File               | Role                                                                               |
|--------------------|------------------------------------------------------------------------------------|
| `stronghold.ini`   | PlatformIO environment `stronghold_bl128`, added to upstream's `platformio.ini`    |
| `my_machine_map.h` | upstream `boards/btt_scylla_map.h` with this machine's endstop connectors          |
| `my_plugin.c`      | StrongHold spindle monitor plugin                                                  |

Build options (`stronghold.ini`):

- `BOARD_MY_MACHINE` selects `boards/my_machine_map.h`; `HSE_VALUE=25000000` for the
  Scylla's crystal.
- `TRINAMIC_ENABLE=5160`: the four TMC2160s are driven with the TMC5160 code over
  software SPI, 50 mΩ sense resistors (the map sets `TRINAMIC_R_SENSE 50`).
- `Y_GANGED=1 Y_AUTO_SQUARE=1`: motor 4 (the A driver) is Y2 with its own limit input.
  Core derives the motor count from this; never set `N_ABC_MOTORS` by hand.
- `SPINDLE0_ENABLE=SPINDLE_HUANYANG1` + `MODBUS_ENABLE=1`: Huanyang v1 VFD over RS485
  on USART1 (PA9/PA10), auto-direction transceiver.
- `ESP_AT_ENABLE=1`: ESP32 WiFi plugin on USART2 (PA2/PA3), inert until the module
  runs ESP-AT (`../esp-at/README.md`).
- `CONTROL_ENABLE=0`: no reset/feed-hold/cycle-start inputs; nothing is wired to them
  and a floating opto input could assert one.
- `SDCARD_ENABLE=1` (SDIO), `USB_SERIAL_CDC=1`.

### Pin map

Only the limit and auxiliary-input lines differ from upstream:

| Symbol                    | Upstream     | Here         | Why                   |
|---------------------------|--------------|--------------|-----------------------|
| `Y_LIMIT`                 | PA8 (Y-MIN)  | PD14 (Y-MAX) | Y1 sensor is on Y-MAX |
| `M3_LIMIT`                | PD15 (A-MIN) | PD13 (A-MAX) | Y2 sensor is on A-MAX |
| `Z_LIMIT`                 | PC7 (Z-MIN)  | PD12 (Z-MAX) | Z sensor is on Z-MAX  |
| `AUXINPUT0` (safety door) | PD13         | PD15         | freed pin             |
| `AUXINPUT4` (feed hold)   | PD14         | PA8          | freed pin             |
| `AUXINPUT5` (cycle start) | PD12         | PC7          | freed pin             |

X stays on PD11 (X-MIN). Each STM32 pin *number* is one EXTI interrupt line shared
across ports, so limit pins need distinct numbers: 11, 12, 13, 14 are.

### Spindle monitor plugin

`my_plugin.c` polls the VFD plugin's data every 200 ms while the spindle is on (the
VFD layer itself re-reads the VFD at most every 150 ms over RS485).

- **Stall**: once the VFD has reached 90 % of the programmed RPM, a drop below `$453` %
  prints a message and asserts the safety-door realtime command (feed hold, spindle
  off, Z park per `$41`-`$59`; cycle start resumes with the `$392` spin-up delay). A
  stall during a feed hold prints the message, and cycle start then goes to the same
  safety-door pause unless the spindle has recovered.
- **Idle baseline**: `M3` counts as at speed from 90 %, while the VFD is still
  accelerating and drawing extra current. The plugin holds the program there until the
  speed is steady, averages five readings as the idle load for that rpm, then lets
  motion start. That adds one to three seconds to each `M3`; after five it gives up,
  warns and keeps the previous value. It reports
  `[MSG:Info: Spindle idle load 43.5% at 12000 RPM]`.
- **Cutting load**: total and idle current add in quadrature in an induction motor, so
  the torque-producing part is `sqrt(load² − idle²)`, in percent of the rated current
  (VFD PD142) like `|Sl:`. `$450` (warning, latched, after `$452` polls) and `$451`
  (pause, 0 = off) act on that value, except while the spindle is spinning up. With no
  baseline yet the total is used, which errs on the high side.
- **Report**: `|SM:<idle>,<cut>` is appended to status reports whenever either changes
  (or on a full report, realtime `0x87`), alongside the core's `|FS:feed,rpm,actual`
  and the VFD layer's `|Sl:total`. That is the feed for a sender-side dashboard:
  chip load from `FS:`, cutting power from `SM:`, wear trend from both over time.

Settings use grblHAL's user range `$450`-`$453`. RS485 loss is not its job: the VFD
layer raises alarm 19.

### Bootloader flavour

The env links at 0x08020000 (`STM32H723VGTX_BL_FLASH.ld`), 128 KB into flash, so the
BTT bootloader in the first 128 KB stays intact and flashes `firmware.bin` from an SD
card. The alternative (`STM32H723VGTX_FLASH.ld`, start of flash, DFU over USB with the
BOOT button) overwrites that bootloader, after which SD-card flashing, and rollback to
RRF, need DFU and a bootloader restore. grblHAL/core discussion #868 is what the wrong
choice looks like: no USB port after flashing from the card.

## Prerequisites

- Go, for `tools/cmd/fetch-upstream` (source fetch) and `tools/cmd/grblhal-send`.
- PlatformIO: `brew install platformio`. It is Python, but upstream ships no other
  build system; Homebrew keeps it out of the repo. The first build downloads the ARM
  GCC toolchain and ST's HAL package (about 1 GB) into `~/.platformio`.

## Build

```
make firmware            # bash grblhal/firmware/build.sh
make firmware-rebuild    # same with -clean: re-unpack the upstream sources first
make clean               # delete build/, out/ (tarball cache included)
```

`build.sh` unpacks the pinned tarballs into `build/src/` (cached in `build/cache/`),
copies the map into `build/src/boards/` and the plugin into `build/src/Src/`, writes
`build/src/platformio.ini` as upstream's file (kept as `platformio.ini.upstream`) plus
`stronghold.ini`, runs `pio run -e stronghold_bl128`, and copies the result to `out/`:

- `out/firmware.bin` - what goes on the card
- `out/firmware.elf` - for `arm-none-eabi-nm`/`readelf` when debugging
- `out/firmware.txt` - build time, upstream commit, sha256, size

`build/` and `out/` are not committed. A build takes about a minute after the first.

## Checking a build

Without the board: `make check` (Go vet/build, `bash -n build.sh`), and
`strings out/firmware.bin | grep -E 'StrongHold|HUANYANG|ESP-AT|PTRGH'` must find the
board name, the VFD plugin, ESP-AT and the passthrough command.

With the board: `make info` after flashing; see the runbook for the expected output.

## Changing things

- **Pin map**: edit `my_machine_map.h`, keep the EXTI rule above, rebuild, `make info`
  and check `$pins`.
- **Plugin**: edit `my_plugin.c`. Hooks it relies on: `my_plugin_init()`,
  `grbl.on_report_options`, `task_run_on_startup`/`task_add_delayed`, `spindle_get()`,
  `spindle->get_state/get_data`, `vfd_get_active()->get_load`,
  `grbl.enqueue_realtime_command(CMD_SAFETY_DOOR)`, `settings_register`, `nvs_alloc`.
- **Options**: edit `stronghold.ini`. Worth knowing: `SDCARD_ENABLE=2` adds YModem
  upload to the card over serial; `CONTROL_ENABLE` back to default once buttons are
  wired to the freed inputs.
- **Newer upstream**: `make upstream SHA=<commit>` rewrites `upstream.lock` through the
  GitHub API (set `GITHUB_TOKEN` if rate-limited). A short SHA, branch or tag is saved as
  the full commit; an unknown one fails and leaves the lock alone. Then diff
  `build/src/boards/btt_scylla_map.h` against `my_machine_map.h` (only the rows in the
  table above should differ), check the grblHAL changelog for settings changes,
  rebuild, reflash, and repeat the runbook's first-boot checks. Settings live in the
  last 128 KB flash sector and can be reset by a layout change; `../settings.txt` is
  what to reload.
