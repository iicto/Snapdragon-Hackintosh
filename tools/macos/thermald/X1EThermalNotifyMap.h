// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EThermalNotifyMap.h — Pure portable policy for x1e-thermald:
//   1. Maps X1E TSENS debug.x1e_thermal_state (0=normal, 1=soft, 2=critical)
//      to macOS OSThermalPressureLevel (com.apple.system.thermalpressurelevel).
//   2. Mirrors macOS Low Power Mode (NSProcessInfo.lowPowerModeEnabled) into
//      debug.x1e_power_profile without overriding manual perf(1)/eff(2) overrides.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X1E_THERMAL_STATE_SYSCTL   "debug.x1e_thermal_state"
#define X1E_POWER_PROFILE_SYSCTL   "debug.x1e_power_profile"
#define X1E_THERMAL_NOTIFY_NAME    "com.apple.system.thermalpressurelevel"

enum {
    X1E_OSX_THERMAL_PRESSURE_NOMINAL  = 0,
    X1E_OSX_THERMAL_PRESSURE_MODERATE = 1,
    X1E_OSX_THERMAL_PRESSURE_HEAVY    = 2,
    X1E_OSX_THERMAL_PRESSURE_TRAPPING = 3,
    X1E_OSX_THERMAL_PRESSURE_SLEEPING = 4,
};

enum {
    X1E_PROFILE_AUTO       = 0,
    X1E_PROFILE_PERF       = 1,
    X1E_PROFILE_EFFICIENCY = 2,
    X1E_PROFILE_LOW_POWER  = 3,
};

#define X1E_THERMAL_PRESSURE_UNKNOWN UINT64_MAX

static inline uint64_t x1e_thermal_pressure_from_state(int64_t state)
{
    if (state < 0)
        return X1E_THERMAL_PRESSURE_UNKNOWN;
    if (state == 0)
        return X1E_OSX_THERMAL_PRESSURE_NOMINAL;
    if (state == 1)
        return X1E_OSX_THERMAL_PRESSURE_MODERATE;
    if (state == 2)
        return X1E_OSX_THERMAL_PRESSURE_HEAVY;
    // Wave 3A: 4-stage envelope (0=Nominal, 1=Fair, 2=Serious, 3=Critical) caps at TRAPPING(3);
    // NEVER emit SLEEPING(4), which triggers macOS forced thermal sleep.
    return X1E_OSX_THERMAL_PRESSURE_TRAPPING;
}

static inline bool x1e_thermal_pressure_should_post(uint64_t last, uint64_t next)
{
    return next != X1E_THERMAL_PRESSURE_UNKNOWN && next != last;
}

// Decide the next debug.x1e_power_profile value when macOS Low Power Mode changes.
// Returns true and writes *out_profile if sysctl should be updated; false to leave untouched.
static inline bool x1e_lpm_next_power_profile(bool low_power_enabled,
                                              int current_profile,
                                              bool daemon_owns_lpm,
                                              int *out_profile,
                                              bool *out_daemon_owns)
{
    if (!out_profile || !out_daemon_owns)
        return false;
    if (low_power_enabled) {
        *out_daemon_owns = true;
        if (current_profile == X1E_PROFILE_LOW_POWER)
            return false;
        *out_profile = X1E_PROFILE_LOW_POWER;
        return true;
    }
    // Low Power Mode turned off: restore AUTO(0) only if this daemon put it into LOW_POWER(3)
    // and the user did not manually switch to PERF(1) or EFFICIENCY(2) in the meantime.
    *out_daemon_owns = false;
    if (daemon_owns_lpm && current_profile == X1E_PROFILE_LOW_POWER) {
        *out_profile = X1E_PROFILE_AUTO;
        return true;
    }
    return false;
}

#ifdef __cplusplus
}
#endif
