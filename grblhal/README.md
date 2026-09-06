# grblHAL on the StrongHold

The BTT Scylla runs grblHAL (dresco's STM32H7xx driver) since 2026-09-06, replacing
RepRapFirmware (`../rrf/`). What this buys: a native Huanyang VFD plugin over RS485
instead of a meta-G-code daemon, ganged-Y auto-squaring, the whole grbl sender
ecosystem, and a firmware that is built from source here with a small custom plugin.

Hardware facts (screws, motors, sensors, VFD, physics) live in `../MACHINE.md`. This
directory holds everything firmware-side.

```
firmware/
  build.sh            fetch pinned upstream, overlay, build with PlatformIO -> out/firmware.bin
  upstream.lock       dresco/STM32H7xx and every submodule, pinned by commit
  stronghold.ini      PlatformIO env: board, plugins, options (appended to upstream's ini)
  my_machine_map.h    Scylla pin map with this machine's endstop connectors
  my_plugin.c         StrongHold spindle monitor (stall detection, load warning)
settings.txt          every $-setting, commented; the source of truth for the controller
macros/warmup.nc      spindle warm-up
esp-at/README.md      WiFi through the on-board ESP32 (optional, later)
../tools/             Go tools: fetch-upstream (used by build.sh), grblhal-send (USB streaming)
```

## Build

Needs Go and PlatformIO (`brew install platformio`; it is Python, but upstream provides
no other build system and Homebrew keeps it out of the repo).

```
bash grblhal/firmware/build.sh          # -clean to re-unpack sources
```

The first run downloads the ST toolchain (about 1 GB) and every upstream tarball in
`upstream.lock` (cached under `firmware/build/cache/`). Output: `firmware/out/firmware.bin`
plus `firmware.txt` with the upstream commit and a checksum. `build/` and `out/` are
not committed.

What the build is (`firmware/stronghold.ini`):

- `BOARD_MY_MACHINE` -> `boards/my_machine_map.h`, `HSE_VALUE=25000000`
- `TRINAMIC_ENABLE=5160`: the TMC2160s are driven with the TMC5160 code over software
  SPI, 50 mΩ sense (same as the RRF `board.txt` did)
- `Y_GANGED=1 Y_AUTO_SQUARE=1`: motor 4 (A driver) is Y2 with its own limit input
- `SPINDLE0_ENABLE=SPINDLE_HUANYANG1`, `MODBUS_ENABLE=1`: Huanyang v1 VFD on USART1
- `ESP_AT_ENABLE=1`: ESP32 WiFi plugin (inert until the module runs ESP-AT)
- `CONTROL_ENABLE=0`: no reset/hold/start inputs, nothing is wired to them
- SD card, USB CDC serial, 128 KB flash offset for the BTT SD-card bootloader

## Flash

1. FAT32 microSD. Keep the RRF card untouched; it is the rollback.
2. Copy `firmware/out/firmware.bin` to the card root.
3. Card in, power up V-MCU and V-Motor (the Trinamic drivers are configured at boot and
   need motor power; without it run `M122I` later). The BTT bootloader flashes the file
   and renames it `FIRMWARE.CUR`.
4. USB: the board shows up as `/dev/cu.usbmodem*` (115200, rate is ignored).

This is the "bootloader" flavour of the build (grblHAL/core discussion #868 is the
failure you get with the other one). Flashing any other firmware.bin later, RRF
included, works the same way.

## First boot

```
cd tools
go run ./cmd/grblhal-send -cmd '$I' -cmd '$pins'
```

`$I` must show `[BOARD:BTT Scylla (StrongHold)]` and plugins for Trinamic, HUANYANG VFD,
ESP-AT, SD card and "StrongHold spindle monitor". `$pins` must list X, Y, Z and M3 limits
on PD11, PD14, PD12, PD13 and no control inputs.

Then reset settings once and load ours:

```
go run ./cmd/grblhal-send -cmd '$RST=*'
go run ./cmd/grblhal-send ../grblhal/settings.txt
go run ./cmd/grblhal-send -cmd '$$'
```

The tool sends one line at a time and stops counting `ok`s at the first `error:`; the
exit status is the number of failures. `$$` output is in the same `$n=v` form as
`settings.txt`, so the two can be diffed.

Three settings are carried over from RRF as guesses and must be checked at the machine
before homing: `$5` limit polarity (`?` shows `Pn:` flags; hold steel to each sensor),
`$3` axis direction and `$8` Y2 direction (jog 10 mm, watch which way things go). Then
`$HZ`, `$HX`, `$HY` separately, and finally `$H`.

Settings live in the last 128 KB flash sector (EEPROM emulation). A firmware rebuild
with a changed settings layout can reset them; `settings.txt` is what to reload.

## Sender

gSender (macOS build, supports grblHAL) over USB, or over WiFi once `esp-at/` is done.
ioSender (Windows) is the reference grblHAL sender and shows the VFD load field `|Sl:`;
gSender may not, but the monitor's `[MSG:...]` lines appear in any console.
`macros/warmup.nc` can be run from the sender or from the card (`$F=warmup.nc`).

## VFD and wiring

Huanyang HY02D223B, RS485 A/B to the VFD RS+/RS-, the Scylla's RS485 selector on MCU.
Panel parameters:

| Param | Value | Why |
|---|---|---|
| PD001 | 2 | run/stop from the RS485 port (was going to be 1 under RRF) |
| PD002 | 2 | frequency from the RS485 port |
| PD005 | 400 | max frequency Hz; the plugin reads it to cap `$30` |
| PD011 | as required | min frequency; read for `$31` |
| PD014 | < 15 | accel time s, must finish inside `$394` |
| PD142 | nameplate A | rated motor current; load percentage is relative to it |
| PD144 | 3000 | RPM at 50 Hz, 2-pole spindle; every RPM the plugin sends or reads scales from this |
| PD163 | 1 | slave address = `$460` |
| PD164 | 1 | 9600 baud = `$374=2` |
| PD165 | 3 | RTU 8N1 = `$681=0` |

SP-EN, SP-DIR and SP-COM on the SPIN connector stay unconnected. Endstop plugs stay where
they were for RRF (X-MIN, Y-MAX, A-MAX, Z-MAX); the pin map was written to match.

## How it behaves

- `M3 Sn` blocks until the VFD reports the speed within `$340` percent, or raises
  alarm 14 after `$394` seconds. Loss of RS485 replies raises alarm 19.
- The spindle monitor (`my_plugin.c`) polls every 500 ms while the spindle is on. After
  the VFD has reached 90 percent of the target once, output below `$453` percent of it
  is a fault: message, then the safety-door sequence (feed hold, spindle off, Z parks
  per `$41`-`$59`). Cycle start resumes with the `$392` spin-up delay. Load at or above
  `$450` percent for `$452` polls logs a warning; `$451` (off by default) pauses the same
  way.
- Machine coordinates follow grbl convention: X runs -700..0 (homed at X-MIN), Y and Z
  home to 0 at their MAX sensors and run negative from there. Work offsets (G54) hide
  this from G-code.

## Rollback

RRF card back in, `firmware_scylla1_0_h723.bin` renamed `firmware.bin` on it, power-cycle.
Set the VFD to whatever `rrf/sys/config.g` expects (PD001=1 with hardware enable).

## Updating upstream

```
cd tools && go run ./cmd/fetch-upstream -dir ../grblhal/firmware -resolve dresco/STM32H7xx@<sha>
```

rewrites `upstream.lock`. Then diff `firmware/build/src/boards/btt_scylla_map.h` against
`my_machine_map.h` (only the limit and aux-input lines should differ), rebuild, reflash,
and re-check `$I`, `$pins` and `$$`.
