; spindle-daemon.g - Huanyang HY02D223B VFD: speed over RS485, monitoring
;
; Run/stop/direction are HARDWARE signals: RRF drives SP-EN/SP-DIR (created by
; M950 R0 in config.g) wired to the VFD's FOR/REV terminals with SP-COM to DCM,
; and the VFD has PD001=1 (terminal run commands). A controller halt or power
; loss drops the enable line and stops the spindle - the failsafe path does not
; depend on this daemon running.
;
; This daemon:
;   1. writes the target frequency (function 0x05, Hz x 100) whenever the
;      commanded spindle speed changes;
;   2. polls output frequency and current into globals (global.vfdHz,
;      global.vfdAmps, global.vfdLoadPct);
;   3. detects a VFD fault or stall - spindle commanded but the VFD is not
;      turning it after the ramp-up grace period, or goes offline mid-job -
;      and pauses a running job (M25) with an error message;
;   4. watches load and raises a latched warning when it stays above
;      global.spindleLoadWarnPct, optionally pausing the job above
;      global.spindleLoadPausePct (0 = never pause, the default).
;
; Protocol details: Huanyang_RS485_Protocol_Notes.md. Frames exclude addr+CRC
; (M260.4 adds both). Requires M575 P1 B9600 S7 and VFD PD002=2, PD163=1,
; PD164=1 (9600), PD165=3 (RTU 8N1).
;
; A failed M260.4 reports an error but does not abort the macro; 'result' is
; non-zero afterwards and the V variable is not an array. Every transaction is
; checked and a dead VFD (unpowered, unwired) sets global.vfdOnline = false and
; backs the poll off (up to a minute while idle, 2s while a spindle command is
; pending) instead of spamming the console. The idle backoff is a 1s loop that
; exits the moment the spindle is commanded, so an M3 issued right after the
; VFD is powered never runs at a stale frequency for longer than one poll.
;
; RRF only validates the slave address and CRC of a reply; the VFD signals a
; rejected request by setting the top bit of the function byte (0x84), so the
; function byte is checked before the payload is trusted. The VFD needs >=50ms
; quiet time between frames (protocol notes), hence the G4 P50 before each one.

; Conditions containing round brackets must be wrapped in { } - in CNC mode
; (M453) RRF treats bare ( ) as comments and reports "unknown value 'exists'".
if {!exists(global.runDaemon)}
    global runDaemon = true

; --- readbacks ---
if {!exists(global.vfdHz)}
    global vfdHz = 0.0          ; output frequency read back from the VFD
if {!exists(global.vfdAmps)}
    global vfdAmps = 0.0        ; output current read back from the VFD
if {!exists(global.vfdLoadPct)}
    global vfdLoadPct = 0.0     ; vfdAmps as a percentage of spindleRatedAmps
if {!exists(global.vfdSetHz100)}
    global vfdSetHz100 = -1     ; last commanded frequency, Hz x 100; -1 = never sent
if {!exists(global.vfdSetTime)}
    global vfdSetTime = 0       ; state.upTime when the frequency was last changed
if {!exists(global.vfdOnline)}
    global vfdOnline = false    ; true while the VFD answers on RS485
if {!exists(global.vfdAtSpeed)}
    global vfdAtSpeed = false   ; VFD output has reached the commanded frequency since the last speed change
if {!exists(global.vfdFault)}
    global vfdFault = false     ; latched: spindle commanded but VFD not turning it
if {!exists(global.spindleOverload)}
    global spindleOverload = false ; latched: load above spindleLoadWarnPct

; --- tunables (set from the console or a macro; persist until reboot) ---
; Load is scaled against the rated motor current the VFD holds in PD142, read
; once over RS485 when the VFD comes online. The VFD (HY02D223B) itself is
; rated 11A output; a 2.2kW 220V spindle is typically 8-9A on its nameplate.
if {!exists(global.spindleRatedAmps)}
    global spindleRatedAmps = 0.0   ; 0 = read from VFD PD142 (rated motor current, set on the panel from the spindle nameplate)
if {!exists(global.spindleLoadWarnPct)}
    global spindleLoadWarnPct = 50  ; wood on a 2.2kW spindle normally sits well under this
if {!exists(global.spindleLoadPausePct)}
    global spindleLoadPausePct = 0  ; pause a running job above this; 0 = warn only
if {!exists(global.spindleLoadHoldPolls)}
    global spindleLoadHoldPolls = 3 ; consecutive polls (~0.6s each) above threshold before acting
if {!exists(global.spindleRampSeconds)}
    global spindleRampSeconds = 15  ; start-up grace: only applies until OutF first reaches the target - must exceed VFD PD014 accel time
if {!exists(global.spindleOfflineSeconds)}
    global spindleOfflineSeconds = 10 ; VFD silent this long while commanded = fault

var overPolls = 0               ; consecutive polls above the warn threshold
var pauseOverPolls = 0          ; consecutive polls above the pause threshold
var offlineSince = -1           ; state.upTime when the VFD stopped answering, -1 = answering

M118 P0 S"VFD daemon started"

while global.runDaemon
    G4 P500

    ; --- is the spindle commanded? target frequency in Hz x 100 ---
    ; (0 when stopped so a restart never resumes at a stale frequency)
    var hz100 = 0
    if spindles[0].state == "forward" || spindles[0].state == "reverse"
        set var.hz100 = {floor(spindles[0].active * 40000 / spindles[0].max)}
        if var.hz100 > 40000
            set var.hz100 = 40000
    if var.hz100 == 0
        ; spindle stopped: clear latches so the next start gets fresh checks
        set global.vfdFault = false
        set global.vfdAtSpeed = false
        set global.spindleOverload = false
        set var.overPolls = 0
        set var.pauseOverPolls = 0

    ; --- poll VFD: output frequency (function 04, item 1 = OutF) ---
    ; reply: [func, len, item, hi, lo]
    G4 P50
    M260.4 P1 A1 B{0x04, 0x01, 0x01} R5 V"outF"
    var ok = false                  ; nested checks: || is not documented as short-circuit and outF is not an array on failure
    if result == 0
        if var.outF[0] == 0x04
            set var.ok = true
    if !var.ok
        set global.vfdOnline = false
        set global.vfdSetHz100 = -1 ; force a fresh frequency write once it is back
        if var.hz100 == 0
            ; VFD not answering, spindle idle - retry after up to a minute,
            ; but bail out as soon as a spindle command arrives
            set var.offlineSince = -1
            var waited = 0
            while var.waited < 60 && spindles[0].state == "stopped"
                G4 S1
                set var.waited = var.waited + 1
        else
            ; spindle commanded but the VFD is silent: after
            ; spindleOfflineSeconds treat it as a fault (VFD lost power?)
            if var.offlineSince < 0
                set var.offlineSince = state.upTime
            if !global.vfdFault && state.upTime - var.offlineSince >= global.spindleOfflineSeconds
                set global.vfdFault = true
                M118 P0 L1 S{"SPINDLE FAULT: VFD not responding for " ^ global.spindleOfflineSeconds ^ "s while spindle commanded"}
                if state.status == "processing"
                    M25
            G4 S2                   ; keep trying to get the speed across
        continue
    set var.offlineSince = -1
    set global.vfdOnline = true
    set global.vfdHz = {(var.outF[3] * 256 + var.outF[4]) / 100}

    ; --- once online: fetch rated motor current from PD142 (function 01, LEN 3, PD, 00 00) ---
    ; Request frame as sent by the LinuxCNC hy_vfd driver; the HY manual (p.~40)
    ; only specifies the reply: [func, len=3, PD, hi, lo], value in 0.1A. An
    ; "unknown function" reply (81 01 PD) is shorter than R5 and shows as a
    ; timeout. Retried each poll until it succeeds.
    if global.spindleRatedAmps <= 0
        G4 P50
        M260.4 P1 A1 B{0x01, 0x03, 142, 0x00, 0x00} R5 V"pd142"
        if result == 0
            if var.pd142[0] == 0x01
                set global.spindleRatedAmps = {(var.pd142[3] * 256 + var.pd142[4]) / 10}
                if global.spindleRatedAmps > 0
                    M118 P0 S{"VFD PD142 rated motor current: " ^ global.spindleRatedAmps ^ "A"}
                else
                    M118 P0 L1 S"VFD PD142 (rated motor current) is 0 - set it from the spindle nameplate; load monitor disabled"

    ; --- poll VFD: output current (function 04, item 2 = OutA) ---
    G4 P50
    M260.4 P1 A1 B{0x04, 0x01, 0x02} R5 V"outA"
    if result == 0
        if var.outA[0] == 0x04
            set global.vfdAmps = {(var.outA[3] * 256 + var.outA[4]) / 10}
            if global.spindleRatedAmps > 0
                set global.vfdLoadPct = {global.vfdAmps * 100 / global.spindleRatedAmps}

    ; --- write the target frequency when it changes (function 05) ---
    if var.hz100 != global.vfdSetHz100
        G4 P50
        M260.4 P1 A1 B{0x05, 0x02, floor(var.hz100 / 256), mod(var.hz100, 256)} R4 V"setF"
        if result == 0
            if var.setF[0] == 0x05
                set global.vfdSetHz100 = var.hz100
                set global.vfdSetTime = state.upTime
                set global.vfdAtSpeed = false

    ; --- fault / stall ---
    ; A tripped VFD (overcurrent, overvoltage, etc.) drops OutF to 0 while the
    ; FOR terminal is still asserted; without this the axes would keep feeding
    ; into stock with a dead spindle. Once OutF has reached the target
    ; (vfdAtSpeed) any drop below half the target is an immediate fault; before
    ; that, the VFD is given spindleRampSeconds to get there.
    if var.hz100 > 0 && global.vfdSetHz100 == var.hz100 && !global.vfdFault
        if global.vfdHz * 100 >= var.hz100 * 0.9
            set global.vfdAtSpeed = true
        if global.vfdAtSpeed || state.upTime - global.vfdSetTime >= global.spindleRampSeconds
            if global.vfdHz * 100 < var.hz100 * 0.5
                set global.vfdFault = true
                M118 P0 L1 S{"SPINDLE FAULT: commanded " ^ (var.hz100 / 100) ^ "Hz, VFD output " ^ global.vfdHz ^ "Hz - check VFD display for fault code"}
                if state.status == "processing"
                    M25

    ; --- load monitor ---
    if var.hz100 > 0
        if global.vfdLoadPct >= global.spindleLoadWarnPct
            set var.overPolls = var.overPolls + 1
        else
            set var.overPolls = 0
            if global.spindleOverload
                set global.spindleOverload = false
                M118 P0 L2 S{"Spindle load back to " ^ floor(global.vfdLoadPct) ^ "%"}
        if !global.spindleOverload && var.overPolls >= global.spindleLoadHoldPolls
            set global.spindleOverload = true
            M118 P0 L1 S{"SPINDLE LOAD HIGH: " ^ floor(global.vfdLoadPct) ^ "% (" ^ global.vfdAmps ^ "A) at " ^ spindles[0].active ^ " RPM - dull cutter or feed too aggressive?"}
        if global.spindleLoadPausePct > 0
            if global.vfdLoadPct >= global.spindleLoadPausePct
                set var.pauseOverPolls = var.pauseOverPolls + 1
            else
                set var.pauseOverPolls = 0
            if var.pauseOverPolls >= global.spindleLoadHoldPolls && state.status == "processing"
                M118 P0 L1 S{"SPINDLE OVERLOAD: " ^ floor(global.vfdLoadPct) ^ "% - pausing job"}
                M25
                set var.pauseOverPolls = 0

M118 P0 S"VFD daemon stopped"
