/*
  my_plugin.c - StrongHold spindle monitor

  grblHAL plugin for the RatRig StrongHold (BTT Scylla, Huanyang HY02D223B VFD).
  Reproduces the two jobs the RepRapFirmware spindle-daemon.g did that grblHAL's
  Huanyang v1 VFD plugin does not:

    1. Stall / VFD trip detection while running. grblHAL checks "at speed" only
       when the spindle is started (M3 blocks until the VFD reports the programmed
       frequency, or raises alarm 14 after $394 seconds). A VFD that trips mid-cut
       (overcurrent, overvoltage, ...) drops its output to 0 Hz while the axes keep
       feeding. This plugin watches the RPM the VFD reports and, once the spindle
       has reached speed, treats a drop below $453 percent of the programmed RPM as
       a fault: it prints a message and asserts the safety-door realtime command,
       which feed-holds, stops the spindle and parks Z ($41-$59). Cycle start
       resumes the job after the $392 spin-up delay and at-speed check.

    2. Load monitoring. The VFD plugin reads output current and the rated motor
       current (PD142) and exposes load as a percentage (also reported as |Sl:nn.n
       in status reports). Load at or above $450 percent for $452 consecutive polls
       raises a latched warning message; a second threshold $451 (0 = off) pauses
       the job the same way as a stall.

  Loss of VFD communication is not handled here: the VFD layer raises alarm 19.

  Settings (grblHAL user-defined range):
    $450  load warning threshold, percent of rated current       default 50
    $451  load pause threshold, percent, 0 = never pause          default 0
    $452  consecutive 500 ms polls above a threshold before acting default 3
    $453  stall threshold, percent of programmed RPM              default 50

  Core hooks used (grblHAL core as of 2026-09): my_plugin_init(),
  grbl.on_report_options, task_run_on_startup(), task_add_delayed(), spindle_get(),
  spindle->get_state(), spindle->get_data(), vfd_get_active()->get_load(),
  grbl.enqueue_realtime_command().
*/

#include "driver.h"

#if VFD_ENABLE

#include <stdio.h>
#include <string.h>

#include "grbl/hal.h"
#include "grbl/task.h"
#include "grbl/report.h"
#include "grbl/protocol.h"
#include "grbl/state_machine.h"
#include "grbl/nvs_buffer.h"
#include "spindle/vfd/spindle.h"

#define MONITOR_VERSION     "0.1"
#define MONITOR_POLL_MS     500
#define AT_SPEED_FRACTION   0.9f    // output must reach this fraction of the target once before stall detection arms

typedef struct {
    float load_warn_pct;    // $450
    float load_pause_pct;   // $451
    uint8_t hold_polls;     // $452
    float stall_pct;        // $453
} monitor_settings_t;

static monitor_settings_t monitor;
static nvs_address_t nvs_address;
static on_report_options_ptr on_report_options;

static struct {
    float programmed;       // rpm_programmed seen on the previous poll
    bool armed;             // output reached AT_SPEED_FRACTION of programmed since the last speed change
    bool stalled;           // latched until the spindle is commanded off
    bool overload;          // latched load warning
    uint8_t warn_polls;
    uint8_t pause_polls;
} st;

static void reset_state (void)
{
    memset(&st, 0, sizeof(st));
}

// Feed hold, spindle off and Z park through the safety door mechanism; cycle start resumes.
static void pause_job (const char *msg)
{
    report_message(msg, Message_Warning);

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

static void monitor_poll (void *data)
{
    task_add_delayed(monitor_poll, NULL, MONITOR_POLL_MS);

    spindle_ptrs_t *spindle = spindle_get(0);

    if(spindle == NULL || spindle->type != SpindleType_VFD || spindle->get_data == NULL)
        return;

    spindle->get_state(spindle);    // asks the VFD for output frequency and current (rate limited by the VFD layer)

    spindle_data_t *sd = spindle->get_data(SpindleData_RPM);

    if(!(sd->state_programmed.on && sd->rpm_programmed > 0.0f)) {
        if(st.armed || st.stalled || st.overload || st.warn_polls || st.pause_polls)
            reset_state();
        return;
    }

    // --- stall / VFD trip ---

    if(sd->rpm_programmed != st.programmed) {
        st.programmed = sd->rpm_programmed;
        st.armed = false;
    }

    if(!st.armed)
        st.armed = sd->rpm >= st.programmed * AT_SPEED_FRACTION;
    else if(!st.stalled && sd->rpm < st.programmed * monitor.stall_pct / 100.0f) {
        char msg[100];
        st.stalled = true;
        snprintf(msg, sizeof(msg), "SPINDLE FAULT: commanded %lu RPM, VFD output %lu RPM - check VFD display for fault code",
                  (unsigned long)st.programmed, (unsigned long)sd->rpm);
        pause_job(msg);
    }

    // --- load ---

    const vfd_ptrs_t *vfd = vfd_get_active();

    if(vfd == NULL || vfd->get_load == NULL)
        return;

    float load = vfd->get_load();   // percent of PD142 rated current; 0.0 until PD142 has been read
    uint8_t hold = monitor.hold_polls ? monitor.hold_polls : 1;

    if(monitor.load_warn_pct > 0.0f) {

        if(load >= monitor.load_warn_pct) {
            if(st.warn_polls < 255)
                st.warn_polls++;
        } else {
            st.warn_polls = 0;
            if(st.overload) {
                char msg[48];
                st.overload = false;
                snprintf(msg, sizeof(msg), "Spindle load back to %lu%%", (unsigned long)load);
                report_message(msg, Message_Info);
            }
        }

        if(!st.overload && st.warn_polls >= hold) {
            char msg[100];
            st.overload = true;
            snprintf(msg, sizeof(msg), "SPINDLE LOAD HIGH: %lu%% at %lu RPM - dull cutter or feed too aggressive?",
                      (unsigned long)load, (unsigned long)st.programmed);
            report_message(msg, Message_Warning);
        }
    }

    if(monitor.load_pause_pct > 0.0f) {

        if(load >= monitor.load_pause_pct) {
            if(st.pause_polls < 255)
                st.pause_polls++;
        } else
            st.pause_polls = 0;

        if(st.pause_polls >= hold && state_get() == STATE_CYCLE) {
            char msg[48];
            st.pause_polls = 0;
            snprintf(msg, sizeof(msg), "SPINDLE OVERLOAD: %lu%% - pausing job", (unsigned long)load);
            pause_job(msg);
        }
    }
}

// --- settings ---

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
    { Setting_UserDefined_0, "Latched warning when VFD load stays at or above this percentage of the rated motor current (VFD PD142) for the hold count. 0 disables." },
    { Setting_UserDefined_1, "Pause the job (safety door: hold, spindle off, park) when load stays at or above this percentage for the hold count. 0 disables." },
    { Setting_UserDefined_2, "Consecutive 500 ms polls above a load threshold before acting." },
    { Setting_UserDefined_3, "Once the spindle has reached speed, VFD output below this percentage of the programmed RPM is treated as a stall or trip and pauses the job." }
};

static void monitor_settings_save (void)
{
    hal.nvs.memcpy_to_nvs(nvs_address, (uint8_t *)&monitor, sizeof(monitor_settings_t), true);
}

static void monitor_settings_restore (void)
{
    monitor.load_warn_pct = 50.0f;
    monitor.load_pause_pct = 0.0f;
    monitor.hold_polls = 3;
    monitor.stall_pct = 50.0f;

    monitor_settings_save();
}

static void monitor_settings_load (void)
{
    if(hal.nvs.memcpy_from_nvs((uint8_t *)&monitor, nvs_address, sizeof(monitor_settings_t), true) != NVS_TransferResult_OK)
        monitor_settings_restore();
}

// --- init ---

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

        task_run_on_startup(monitor_start, NULL);
    }
}

#endif // VFD_ENABLE
