/*
  my_plugin.c - StrongHold spindle monitor (grblHAL plugin)

  Stall: once the VFD has reached speed, output below $453 % of the programmed RPM
  asserts the safety door (hold, spindle off, park). Load: M3 waits for the speed to
  settle and samples the idle current before motion starts; cutting load = sqrt(load^2 - idle^2), percent of the VFD's
  rated current; $450 warns and $451 pauses after $452 polls. Status reports gain
  |SM:idle,cut. RS485 loss is the VFD layer's job (alarm 19).
  Details: grblhal/firmware/README.md
*/

#include "driver.h"

#if VFD_ENABLE

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "grbl/hal.h"
#include "grbl/task.h"
#include "grbl/report.h"
#include "grbl/protocol.h"
#include "grbl/state_machine.h"
#include "grbl/nuts_bolts.h"
#include "grbl/nvs_buffer.h"
#include "spindle/vfd/spindle.h"

#define MONITOR_VERSION     "0.3"
#define MONITOR_POLL_MS     200     // VFD layer caches VFD reads for 150 ms
#define AT_SPEED_FRACTION   0.9f    // stall detection arms once output reaches this
#define BASELINE_SAMPLES    5
#define BASELINE_TIMEOUT_MS 5000
#define STEADY_FRACTION     0.005f  // max speed change between polls while sampling

typedef struct {
    float load_warn_pct;    // $450
    float load_pause_pct;   // $451
    uint8_t hold_polls;     // $452
    float stall_pct;        // $453
} monitor_settings_t;

static monitor_settings_t monitor;
static nvs_address_t nvs_address;
static on_report_options_ptr on_report_options;
static on_spindle_at_speed_ptr on_spindle_at_speed;
static on_realtime_report_ptr on_realtime_report;

static struct {
    float programmed;
    bool armed;
    bool stalled;           // reported; cleared when back at speed or spindle off
    bool overload;          // latched until load drops
    uint8_t warn_polls;
    uint8_t pause_polls;
} st;

static struct {
    float idle;             // 0 = not learned yet; survives spindle stops
    float idle_rpm;
    float cut;
    bool collecting;
    float last_rpm;
    uint8_t steady_polls;
    uint8_t samples;
    float sum;
    bool changed;           // |SM: pending
} bl;

static void reset_state (void)
{
    memset(&st, 0, sizeof(st));
}

static void pause_job (void)
{
    switch(state_get()) {

        case STATE_ALARM:
        case STATE_HOLD:
        case STATE_SAFETY_DOOR:
        case STATE_SLEEP:
            break;

        default:
            grbl.enqueue_realtime_command(CMD_SAFETY_DOOR);
            break;
    }
}

static void set_cut (float cut)
{
    if(cut != bl.cut) {
        bl.cut = cut;
        bl.changed = true;
    }
}

// Idle (magnetising) and torque current add in quadrature.
static float cutting_load (float load)
{
    if(bl.idle <= 0.0f)
        return load;                // no baseline: over-estimate

    return load <= bl.idle ? 0.0f : sqrtf(load * load - bl.idle * bl.idle);
}

static void baseline_done (void)
{
    bl.collecting = false;

    if(bl.samples) {
        char msg[64];
        bl.idle = bl.sum / (float)bl.samples;
        bl.changed = true;
        snprintf(msg, sizeof(msg), "Spindle idle load %s%% at %lu RPM", ftoa(bl.idle, 1), (unsigned long)bl.idle_rpm);
        report_message(msg, Message_Info);
    }
}

// Core calls this before motion continues, so waiting here keeps the cutter out of the
// work until monitor_poll (run by delay_sec) has the idle samples.
static void onSpindleAtSpeed (spindle_ptrs_t *spindle, spindle_state_t state)
{
    if(on_spindle_at_speed)
        on_spindle_at_speed(spindle, state);

    if(state.on && spindle->type == SpindleType_VFD) {

        const vfd_ptrs_t *vfd = vfd_get_active();

        if(vfd == NULL || vfd->get_load == NULL || spindle->get_data == NULL)
            return;

        bool ok = true;
        uint_fast8_t polls = BASELINE_TIMEOUT_MS / MONITOR_POLL_MS;

        bl.last_rpm = 0.0f;
        bl.steady_polls = bl.samples = 0;
        bl.sum = 0.0f;
        bl.idle_rpm = spindle->get_data(SpindleData_RPM)->rpm_programmed;
        bl.collecting = true;

        while(bl.collecting && polls-- && ok)
            ok = delay_sec(MONITOR_POLL_MS / 1000.0f, sys.suspend ? DelayMode_SysSuspend : DelayMode_Dwell);

        if(bl.collecting) {
            bl.collecting = false;
            if(ok) // not aborted
                report_message("Spindle idle load not measured, speed did not settle", Message_Warning);
        }
    }
}

static void monitor_poll (void *data)
{
    task_add_delayed(monitor_poll, NULL, MONITOR_POLL_MS);

    spindle_ptrs_t *spindle = spindle_get(0);

    if(spindle == NULL || spindle->type != SpindleType_VFD || spindle->get_data == NULL)
        return;

    spindle->get_state(spindle);    // triggers the VFD poll

    spindle_data_t *sd = spindle->get_data(SpindleData_RPM);

    if(!(sd->state_programmed.on && sd->rpm_programmed > 0.0f)) {
        if(st.armed || st.stalled || st.overload || st.warn_polls || st.pause_polls)
            reset_state();
        if(bl.collecting)
            baseline_done();
        set_cut(0.0f);
        return;
    }

    if(sd->rpm_programmed != st.programmed) {
        st.programmed = sd->rpm_programmed;
        st.armed = false;
    }

    if(!st.armed)
        st.armed = sd->rpm >= st.programmed * AT_SPEED_FRACTION;
    else if(sd->rpm < st.programmed * monitor.stall_pct / 100.0f) {
        if(!st.stalled) {
            char msg[100];
            st.stalled = true;
            snprintf(msg, sizeof(msg), "SPINDLE FAULT: commanded %lu RPM, VFD output %lu RPM - check VFD display for fault code",
                      (unsigned long)st.programmed, (unsigned long)sd->rpm);
            report_message(msg, Message_Warning);
        }
        pause_job(); // on every poll: after a feed hold, cycle start would feed with the spindle stopped
    } else if(sd->rpm >= st.programmed * AT_SPEED_FRACTION)
        st.stalled = false;

    const vfd_ptrs_t *vfd = vfd_get_active();

    if(vfd == NULL || vfd->get_load == NULL)
        return;

    float load = vfd->get_load();   // 0 until PD142 has been read

    if(bl.collecting) {
        if(st.armed && fabsf(sd->rpm - bl.last_rpm) <= st.programmed * STEADY_FRACTION) {
            if(load > 0.0f) {
                bl.sum += load;
                bl.samples++;
            }
            if(++bl.steady_polls >= BASELINE_SAMPLES)
                baseline_done();
        } else {
            bl.steady_polls = bl.samples = 0;
            bl.sum = 0.0f;
        }
        bl.last_rpm = sd->rpm;
    }

    float cut = cutting_load(load);
    uint8_t hold = monitor.hold_polls ? monitor.hold_polls : 1;

    set_cut(cut);

    if(!st.armed || st.stalled || bl.collecting) { // accelerating draws extra current
        st.warn_polls = st.pause_polls = 0;
        return;
    }

    if(monitor.load_warn_pct > 0.0f) {

        if(cut >= monitor.load_warn_pct) {
            if(st.warn_polls < 255)
                st.warn_polls++;
        } else {
            st.warn_polls = 0;
            if(st.overload) {
                char msg[64];
                st.overload = false;
                snprintf(msg, sizeof(msg), "Spindle load back to %lu%% above idle", (unsigned long)cut);
                report_message(msg, Message_Info);
            }
        }

        if(!st.overload && st.warn_polls >= hold) {
            char msg[120];
            st.overload = true;
            snprintf(msg, sizeof(msg), "SPINDLE LOAD HIGH: %lu%% above idle (%lu%% total) at %lu RPM - dull cutter or feed too aggressive?",
                      (unsigned long)cut, (unsigned long)load, (unsigned long)st.programmed);
            report_message(msg, Message_Warning);
        }
    }

    if(monitor.load_pause_pct > 0.0f) {

        if(cut >= monitor.load_pause_pct) {
            if(st.pause_polls < 255)
                st.pause_polls++;
        } else
            st.pause_polls = 0;

        if(st.pause_polls >= hold && state_get() == STATE_CYCLE) {
            char msg[64];
            st.pause_polls = 0;
            snprintf(msg, sizeof(msg), "SPINDLE OVERLOAD: %lu%% above idle - pausing job", (unsigned long)cut);
            report_message(msg, Message_Warning);
            pause_job();
        }
    }
}

static void onRealtimeReport (stream_write_ptr stream_write, report_tracking_flags_t report)
{
    if(on_realtime_report)
        on_realtime_report(stream_write, report);

    if(bl.changed || report.all) {
        bl.changed = false;
        stream_write("|SM:");
        stream_write(ftoa(bl.idle, 1));
        stream_write(",");
        stream_write(ftoa(bl.cut, 1));
    }
}

static const setting_group_detail_t monitor_groups[] = {
    { Group_Root, Group_UserSettings, "Spindle monitor" }
};

static const setting_detail_t monitor_setting_details[] = {
    { Setting_UserDefined_0, Group_UserSettings, "Spindle load warning", "percent", Format_Decimal, "##0.0", "0", "200", Setting_NonCore, &monitor.load_warn_pct, NULL, NULL },
    { Setting_UserDefined_1, Group_UserSettings, "Spindle load pause", "percent", Format_Decimal, "##0.0", "0", "200", Setting_NonCore, &monitor.load_pause_pct, NULL, NULL },
    { Setting_UserDefined_2, Group_UserSettings, "Spindle monitor hold polls", NULL, Format_Int8, "#0", "1", "20", Setting_NonCore, &monitor.hold_polls, NULL, NULL },
    { Setting_UserDefined_3, Group_UserSettings, "Spindle stall threshold", "percent", Format_Decimal, "##0.0", "0", "100", Setting_NonCore, &monitor.stall_pct, NULL, NULL }
};

static const setting_descr_t monitor_setting_descr[] = {
    { Setting_UserDefined_0, "Latched warning when the cutting load (motor current above idle, percent of the VFD's rated current PD142) stays at or above this for the hold count. 0 disables." },
    { Setting_UserDefined_1, "Pause the job (safety door: hold, spindle off, park) when the cutting load stays at or above this percentage for the hold count. 0 disables." },
    { Setting_UserDefined_2, "Consecutive 200 ms polls above a load threshold before acting." },
    { Setting_UserDefined_3, "Once the spindle has reached speed, VFD output below this percentage of the programmed RPM is treated as a stall or trip and pauses the job." }
};

static void monitor_settings_save (void)
{
    hal.nvs.memcpy_to_nvs(nvs_address, (uint8_t *)&monitor, sizeof(monitor_settings_t), true);
}

static void monitor_settings_restore (void)
{
    monitor.load_warn_pct = 25.0f;
    monitor.load_pause_pct = 0.0f;
    monitor.hold_polls = 5;
    monitor.stall_pct = 50.0f;

    monitor_settings_save();
}

static void monitor_settings_load (void)
{
    if(hal.nvs.memcpy_from_nvs((uint8_t *)&monitor, nvs_address, sizeof(monitor_settings_t), true) != NVS_TransferResult_OK)
        monitor_settings_restore();
}

static void onReportOptions (bool newopt)
{
    on_report_options(newopt);

    if(!newopt)
        report_plugin("StrongHold spindle monitor", MONITOR_VERSION);
}

static void monitor_start (void *data)
{
    task_add_delayed(monitor_poll, NULL, MONITOR_POLL_MS);
}

void my_plugin_init (void)
{
    static setting_details_t setting_details = {
        .groups = monitor_groups,
        .n_groups = sizeof(monitor_groups) / sizeof(setting_group_detail_t),
        .settings = monitor_setting_details,
        .n_settings = sizeof(monitor_setting_details) / sizeof(setting_detail_t),
        .descriptions = monitor_setting_descr,
        .n_descriptions = sizeof(monitor_setting_descr) / sizeof(setting_descr_t),
        .load = monitor_settings_load,
        .restore = monitor_settings_restore,
        .save = monitor_settings_save
    };

    if((nvs_address = nvs_alloc(sizeof(monitor_settings_t)))) {

        settings_register(&setting_details);

        on_report_options = grbl.on_report_options;
        grbl.on_report_options = onReportOptions;

        on_spindle_at_speed = grbl.on_spindle_at_speed;
        grbl.on_spindle_at_speed = onSpindleAtSpeed;

        on_realtime_report = grbl.on_realtime_report;
        grbl.on_realtime_report = onRealtimeReport;

        task_run_on_startup(monitor_start, NULL);
    }
}

#endif // VFD_ENABLE
