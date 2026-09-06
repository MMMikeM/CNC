# RepRapFirmware configuration (superseded)

The StrongHold ran RepRapFirmware 3.6.3 (gloomyandy STM32 port) on the BTT Scylla
until 2026-09-06, when the controller was migrated to grblHAL (see `../grblhal/`).
Nothing here is live. It is kept so the machine can be rolled back and so the
reasoning recorded in the config comments is not lost.

Contents:

- `sys/` - `config.g`, `daemon.g`, `home*.g` as last committed for RRF.
- `spindle-daemon.g` - Huanyang VFD monitor/control loop in RRF meta G-code.
- `spindle-warmup.g` - warm-up macro.
- `RRF_*.md`, `TeamGloomy_*.md` - RRF and TeamGloomy reference extracts.
- `tools/format-gcode.py` - column formatter for RRF meta G-code.

## Rollback to RRF

1. Use the original RRF SD card (it still holds `sys/`, `www/`, `firmware/`) or
   rebuild one from `sys/` plus DWC 3.6.3 in `www/`.
2. Put `firmware_scylla1_0_h723.bin` from the gloomyandy/RRFBuild 3.6.3 release on
   the card root, renamed `firmware.bin`.
3. Insert, power-cycle. The BTT bootloader flashes it and renames it `FIRMWARE.CUR`.
4. Endstop plugs stay where they are: both firmwares use X-MIN, Y-MAX, A-MAX and
   Z-MAX (the grblHAL map was written to match the RRF wiring).
5. Set the VFD back to PD001=1 if the hardware-enable wiring (SP-EN to FOR) is
   fitted; grblHAL runs the VFD with PD001=2.
