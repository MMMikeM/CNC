# grblHAL on the StrongHold

The BTT Scylla runs grblHAL (dresco's STM32H7xx driver) since 2026-09-06, replacing
RepRapFirmware (`../rrf/`). What this buys: a native Huanyang VFD plugin over RS485
instead of a meta-G-code daemon, ganged-Y auto-squaring, the grbl sender ecosystem,
and a firmware built from source here with one small custom plugin.

- **Building the firmware**: `firmware/README.md`
- **Setting the machine up**, in order: `RUNBOOK.md`
- **Hardware and physics**: `../MACHINE.md`

```
firmware/             build recipe, pinned upstream, pin map, spindle monitor plugin
settings.txt          every $-setting, commented; the source of truth for the controller
macros/warmup.nc      spindle warm-up
esp-at/README.md      WiFi through the on-board ESP32 (optional, later)
../tools/             Go tools: fetch-upstream (used by the build), grblhal-send (USB)
../Makefile           make help: build, flash, and board commands
```

## Settings

`settings.txt` is grblHAL's own `$n=v` syntax with `;` comments, so it can be diffed
against what the board prints for `$$` (`make dump`) and imported by any grbl sender.
Change it there, then `make settings`. Three values are carried over from RRF as
guesses and marked VERIFY; the runbook covers confirming them.

## How it behaves

- `M3 Sn` blocks until the VFD reports the speed within `$340` %, or raises alarm 14
  after `$394` seconds. Loss of RS485 replies raises alarm 19.
- The spindle monitor plugin watches the running spindle every 200 ms: output collapsing below
  `$453` % of the programmed speed pauses the job through the safety-door path (feed
  hold, spindle off, Z parks per `$41`-`$59`); cycle start resumes. It learns the idle
  load each time the spindle reaches speed and reports the cutting load above it as
  `|SM:idle,cut` in status reports; sustained cutting load above `$450` logs a
  warning, `$451` can make it pause too.
- Machine coordinates follow grbl convention: X runs -700..0 (homed at X-MIN), Y and
  Z home to 0 at their MAX sensors and run negative from there. Work offsets (G54)
  hide this from G-code.
- Jobs stream from the sender line by line, or run from the SD card with `$F=file`.
