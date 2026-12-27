# StrongHold setup runbook

Bringing the machine up on grblHAL, in order. Each step says what to see before
moving on. Commands are `make` targets from the repo root (`make help`);
`PORT=/dev/cu.usbmodemNNN` overrides port autodetection. You need
`grblhal/firmware/out/firmware.bin` (`make firmware`, see `firmware/README.md`).

Hardware facts and the physics behind the numbers are in `../MACHINE.md`.

## 0. Before power

**Jumpers** (BTT manual §3, physical, not visible from software):

- Limit-input VCC rail on 12 V or 24 V: the SN04-N2 sensors need 6-36 V and will not
  work from 5 V. One jumper sets all eight inputs; 3 A resettable fuse.
- RS485 selector switch on **MCU** (not SoC).
- VUSB jumper **off** whenever a PSU is connected.
- V-EN, V-DIR, Speed-OUT (AO/DO), Vprobe, Vtool: unused, leave as shipped.

**Wiring**:

- Motors: X to X, Y1 to Y, Y2 to A, Z to Z.
- Endstops (brown VCC, blue GND, black IN): X on **X-MIN**, Y1 on **Y-MAX**, Y2 on
  **A-MAX**, Z on **Z-MAX**. Same as the RRF wiring; the pin map matches it.
- RS485: A/B to the VFD RS+/RS-. Twisted pair, away from the motor leads.
- SPIN connector (SP-EN, SP-DIR, SP-COM, SPD, AVR): nothing connected.

**VFD panel** (Huanyang HY02D223B):

| Param | Value          | Why                                                                                       |
|-------|----------------|-------------------------------------------------------------------------------------------|
| PD001 | 2              | run/stop from RS485                                                                       |
| PD002 | 2              | frequency from RS485                                                                      |
| PD005 | 400            | max Hz; the plugin reads it and caps `$30`                                                |
| PD011 | 100            | min Hz (6000 rpm, the warm-up speed); the plugin raises any lower speed to this           |
| PD014 | under 15       | accel seconds; must finish inside `$394`                                                  |
| PD142 | nameplate amps | rated motor current; the load figure is relative to it                                    |
| PD144 | 3000           | rpm at 50 Hz for a 2-pole spindle; every rpm sent or read scales from it                  |
| PD163 | 1              | slave address (`$460`)                                                                    |
| PD164 | 1              | 9600 baud (`$374=2`)                                                                      |
| PD165 | 3              | RTU 8N1 (`$681=0`)                                                                        |

PD044/PD045 (the FOR/REV remap from the RRF plan) are no longer needed.

**SD card**: FAT32, `firmware.bin` on the root. Keep the RRF card as it is; it is the
rollback.

## 1. Flash and first contact

1. Card in. Power **V-MCU and V-Motor** together (the Trinamic drivers are configured
   at boot and need motor power; without it, `make cmd CMD='M122I'` later). V-MOS is
   only needed for the AUX/mist/cool outputs.
2. Wait a few seconds. The bootloader flashes the file and renames it `FIRMWARE.CUR`.
3. USB to the Mac. `make info`. Expected:
   - `[BOARD:BTT Scylla (StrongHold)]`
   - plugins listed: Trinamic, HUANYANG VFD, ESP-AT (says disabled or failed to init
     while the module still runs the RRF image; fine), SDCARD, StrongHold spindle monitor
   - `$pins`: X limit PD11, Y limit PD14, Z limit PD12, M3 limit PD13, probe PE15, no
     control inputs

   No USB port at all: wrong build flavour (`firmware/README.md`, bootloader section).
4. `make settings-reset`: sends `$RST=*` (factory defaults), then streams
   `settings.txt`. Expect `0 failed`. Then `make dump` and compare with `settings.txt`;
   they are the same `$n=v` form.

## 2. Inputs and directions

Motors decoupled from the screws, or carriages mid-travel. Three settings came over
from RRF as guesses and are marked VERIFY in `settings.txt`.

1. **Limit polarity `$5`.** `make cmd CMD='?'` with nothing near the sensors: the
   status line must have no `Pn:` field. Hold steel to each sensor in turn and repeat:
   `Pn:X`, `Pn:Y` (Y1 and Y2 both show as Y), `Pn:Z`. Inverted or stuck means flip the
   corresponding bits of `$5` (X=1, Y=2, Z=4) in `settings.txt` and `make settings`.
   Never changes: sensor VCC rail is wrong or the sensor is dead (NC reads triggered).
2. **Drivers.** `make cmd CMD='M122'` prints each driver's state; all four must be
   present with 1500 mA and 16 microsteps.
3. **Directions `$3` and `$8`.** `make cmd CMD='$X'` clears the alarm, then
   `make cmd CMD='G91 G0 X10'`: the spindle must move toward X+ (away from the X-MIN
   sensor). Same for Y (toward the Y-MAX sensors) and Z (up, toward Z-MAX). Wrong way:
   flip the axis bit in `$3` (X=1, Y=2, Z=4). If Y1 and Y2 move opposite ways, flip `$8`
   (Y=2). Update `settings.txt`, `make settings`.

## 3. Homing

1. `make cmd CMD='$HZ'`: Z rises, touches, backs off 2 mm, re-approaches slowly, backs
   off. Then `$HX`, then `$HY`: both Y motors run until each hits its own sensor; the
   gantry squares itself on the sensors.
2. `make cmd CMD='$H'` for the full cycle (Z, X, Y).
3. Travel check: mark a coupler, `make cmd CMD='G91 G0 X80'`, measure 80 mm. This
   validates the whole steps-per-mm chain.
4. Squareness. After `$HY`, measure the gap from each side of the gantry to the same
   reference at the Y-MAX end (the end plates on both rails). The side with the smaller
   gap sits further toward the sensors and must come back: smaller gap on the A-driver
   side (Y2), `$171 = +d`; smaller gap on the Y-driver side (Y1), `$171 = -d`. The
   offset is applied as an extra pull-off by that motor alone, away from its sensor,
   after both sensors have tripped. Range is -10 to +10 mm; beyond that shim the steel
   target on that side. Home again and the gaps should match.
5. Soft limits: jog toward each end of travel; grblHAL refuses to leave the
   `$130`-`$132` envelope.

Alarms you may meet: 1 hard limit hit, 2 soft limit, 15 second Y motor did not find
its sensor within `$347`-`$349`, 9 sensor never seen while homing, 8 sensor never cleared
on the back-off.

## 4. Spindle

VFD powered, RS485 connected, spindle mounted with nothing in the collet.

1. `make modbus` after a `make info`: TX count rising, zero CRC errors, zero timeouts.
   Timeouts with no CRC errors: wrong PD163/PD164/PD165 or A/B swapped.
2. `make cmd CMD='M3 S12000'`. The command returns `ok` only when the VFD reports the
   speed within `$340` % and the monitor has measured the idle load (one to three
   seconds more), or alarm 14 after `$394` seconds. The monitor prints
   `[MSG:Info: Spindle idle load nn.n% at 12000 RPM]`. Note that number: it is the magnetising current with no cut, and `$450`/`$451` are measured
   above it. `make cmd CMD='?'` shows `|Sl:` (total load, % of PD142) and
   `|SM:idle,cut`. `make cmd CMD='M5'`.
3. `make cmd CMD='M3 S8000'` then `M3 S20000`: speed follows without stopping.
4. Failure paths, each with the spindle running:
   - pull the RS485 plug: alarm 19 within a few seconds, spindle command state lost;
     plug back, `$X`, `M5`.
   - drop PD005 on the panel to well below the running frequency: the monitor prints
     `SPINDLE FAULT`, the machine enters the door state, Z parks, the spindle stops.
     Cycle start (sender button) resumes after the `$392` delay. Restore PD005.
5. `make warmup`: 6000 rpm for two minutes, then stop.

## 5. Sender

gSender (macOS build): connection type USB, any baud, firmware grblHAL. Check that
the status bar shows machine and work positions, that `?`-driven readouts update, and
that the console shows the `[MSG:...]` lines from the monitor. Run a small air job
with the spindle off, then one with the spindle on. ioSender on a Windows machine is
the reference sender and shows the VFD load field; gSender may not.

Jobs stream from the sender line by line; the Mac must stay connected for the whole
job. Running from the card instead: `make cmd CMD='$F'` lists files,
`make cmd CMD='$F=job.nc'` runs one with no sender involvement.

## 6. Later

- WiFi through the ESP32: `esp-at/README.md`.
- YModem upload to the card over serial: `SDCARD_ENABLE=2` in the build.
- Per-axis homing rates: add 512 to `$22`, then `$18x` (locate) and `$19x` (seek).
- Physical feed-hold / cycle-start / reset buttons on the freed MIN inputs:
  `CONTROL_ENABLE` back to default in the build.

## Rollback to RRF

RRF card back in with `firmware_scylla1_0_h723.bin` renamed `firmware.bin` on its
root, power-cycle. Set the VFD to what `../rrf/sys/config.g` expects (PD001=1 with
the hardware-enable wiring, PD044/PD045 remaps). Endstop plugs stay where they are.
