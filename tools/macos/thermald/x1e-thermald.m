// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// x1e-thermald: Lightweight root LaunchDaemon for X1E80100 macOS 27.3.
//   1. Event-driven Low Power Mode bridge: listens for NSProcessInfoPowerStateDidChangeNotification
//      and mirrors macOS Low Power Mode into debug.x1e_power_profile (3=low-power / 0=auto).
//   2. Thermal pressure broadcaster: reads debug.x1e_thermal_state (0..2) and publishes
//      changes to com.apple.system.thermalpressurelevel so Safari, video apps, and powerd
//      gracefully shed load under sustained heat.
//
// Adapted from yzddmr6/onepluspad-2pro-macos erhai-thermald.m.

#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <libkern/OSThermalNotification.h>
#include <notify.h>
#include <os/log.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

#include "X1EThermalNotifyMap.h"

_Static_assert((int)kOSThermalPressureLevelNominal == X1E_OSX_THERMAL_PRESSURE_NOMINAL,
               "Nominal OSThermalPressureLevel mismatch");
_Static_assert((int)kOSThermalPressureLevelModerate == X1E_OSX_THERMAL_PRESSURE_MODERATE,
               "Moderate OSThermalPressureLevel mismatch");
_Static_assert((int)kOSThermalPressureLevelTrapping == X1E_OSX_THERMAL_PRESSURE_TRAPPING,
               "Trapping OSThermalPressureLevel mismatch");
_Static_assert((int)kOSThermalPressureLevelSleeping == X1E_OSX_THERMAL_PRESSURE_SLEEPING,
               "Sleeping OSThermalPressureLevel mismatch");

static os_log_t gLog = NULL;
static int gNotifyToken = NOTIFY_TOKEN_INVALID;
static uint64_t gLastPressure = X1E_THERMAL_PRESSURE_UNKNOWN;
static bool gStderr = false;
static int gLastLowPower = -1;
static bool gDaemonOwnsLpm = false;

static void sync_thermal_pressure(void)
{
    int state = -1;
    size_t sz = sizeof(state);
    if (sysctlbyname(X1E_THERMAL_STATE_SYSCTL, &state, &sz, NULL, 0) != 0)
        return;

    const uint64_t pressure = x1e_thermal_pressure_from_state((int64_t)state);
    if (gNotifyToken == NOTIFY_TOKEN_INVALID ||
        !x1e_thermal_pressure_should_post(gLastPressure, pressure)) {
        return;
    }

    const char *key = kOSThermalNotificationPressureLevelName
                          ? kOSThermalNotificationPressureLevelName
                          : X1E_THERMAL_NOTIFY_NAME;
    const uint32_t setRc = notify_set_state(gNotifyToken, pressure);
    const uint32_t postRc = notify_post(key);
    if (setRc == NOTIFY_STATUS_OK && postRc == NOTIFY_STATUS_OK) {
        gLastPressure = pressure;
        if (gLog)
            os_log(gLog, "x1e_thermal_state %d -> OSThermalPressureLevel %llu",
                   state, (unsigned long long)pressure);
        if (gStderr)
            fprintf(stderr, "x1e-thermald: thermal_state %d -> pressure %llu\n",
                    state, (unsigned long long)pressure);
    } else if (gLog) {
        os_log_error(gLog, "notify update failed (set=%u post=%u)", setRc, postRc);
    }
}

static void sync_low_power_mode(void)
{
    const int lowPower = NSProcessInfo.processInfo.lowPowerModeEnabled ? 1 : 0;
    if (lowPower == gLastLowPower)
        return;

    int curProfile = X1E_PROFILE_AUTO;
    size_t sz = sizeof(curProfile);
    if (sysctlbyname(X1E_POWER_PROFILE_SYSCTL, &curProfile, &sz, NULL, 0) != 0) {
        const int err = errno;
        if (gLog)
            os_log_error(gLog, "read %s failed (errno %d)", X1E_POWER_PROFILE_SYSCTL, err);
        if (gStderr)
            fprintf(stderr, "x1e-thermald: read %s failed (errno %d)\n", X1E_POWER_PROFILE_SYSCTL, err);
        return;
    }

    int nextProfile = curProfile;
    bool nextOwns = gDaemonOwnsLpm;
    const bool needWrite = x1e_lpm_next_power_profile(
        lowPower != 0, curProfile, gDaemonOwnsLpm, &nextProfile, &nextOwns);

    if (needWrite) {
        if (sysctlbyname(X1E_POWER_PROFILE_SYSCTL, NULL, NULL, &nextProfile, sizeof(nextProfile)) != 0) {
            const int err = errno;
            if (gLog)
                os_log_error(gLog, "write %s=%d failed (errno %d)", X1E_POWER_PROFILE_SYSCTL, nextProfile, err);
            if (gStderr)
                fprintf(stderr, "x1e-thermald: write %s=%d failed (errno %d)\n",
                        X1E_POWER_PROFILE_SYSCTL, nextProfile, err);
            return;
        }
        if (gLog)
            os_log(gLog, "Low Power Mode %d -> %s=%d (was %d)",
                   lowPower, X1E_POWER_PROFILE_SYSCTL, nextProfile, curProfile);
        if (gStderr)
            fprintf(stderr, "x1e-thermald: Low Power Mode %d -> %s=%d (was %d)\n",
                    lowPower, X1E_POWER_PROFILE_SYSCTL, nextProfile, curProfile);
    }
    gDaemonOwnsLpm = nextOwns;
    gLastLowPower = lowPower;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        bool doOnce = false;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--once") == 0) {
                doOnce = true;
            } else if (strcmp(argv[i], "--stderr") == 0) {
                gStderr = true;
            } else {
                fprintf(stderr, "usage: x1e-thermald [--once] [--stderr]\n");
                return 2;
            }
        }

        gLog = os_log_create("com.x1e.thermald", "daemon");
        const char *key = kOSThermalNotificationPressureLevelName
                              ? kOSThermalNotificationPressureLevelName
                              : X1E_THERMAL_NOTIFY_NAME;
        const uint32_t regRc = notify_register_check(key, &gNotifyToken);
        if (regRc != NOTIFY_STATUS_OK || gNotifyToken == NOTIFY_TOKEN_INVALID) {
            if (gLog)
                os_log_error(gLog, "notify_register_check(%s) failed: %u", key, regRc);
            if (gStderr)
                fprintf(stderr, "x1e-thermald: notify_register_check(%s) failed: %u\n", key, regRc);
            return 1;
        }

        sync_low_power_mode();
        sync_thermal_pressure();
        if (doOnce) {
            notify_cancel(gNotifyToken);
            return 0;
        }

        // Event-driven macOS Low Power Mode listener (zero polling).
        id obs = [NSNotificationCenter.defaultCenter
            addObserverForName:NSProcessInfoPowerStateDidChangeNotification
                        object:nil
                         queue:NSOperationQueue.mainQueue
                    usingBlock:^(__unused NSNotification *note) {
                        sync_low_power_mode();
                    }];
        (void)obs;

        // Lightweight 2s timer to check debug.x1e_thermal_state (only posts notify(3) on state change).
        dispatch_source_t timer = dispatch_source_create(
            DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
        dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC),
                                  2 * NSEC_PER_SEC, 500 * NSEC_PER_MSEC);
        dispatch_source_set_event_handler(timer, ^{
            sync_thermal_pressure();
        });
        dispatch_resume(timer);

        CFRunLoopRun();
        return 0;
    }
}
