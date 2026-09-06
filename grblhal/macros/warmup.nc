(warmup.nc - spindle warm-up before a job: 6000 rpm for 2 minutes)
(Run from the sender, or from the SD card with $F=warmup.nc)
(M3 blocks until the VFD reports at-speed, or alarms 14 after $394 seconds)
M3 S6000
G4 P120
M5
M2
