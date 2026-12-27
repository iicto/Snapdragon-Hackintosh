// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan unit tests for X1EThermalNotifyMap.h.

#include "X1EThermalNotifyMap.h"

#include <assert.h>
#include <stdio.h>

int main(void)
{
    assert(x1e_thermal_pressure_from_state(-1) == X1E_THERMAL_PRESSURE_UNKNOWN);
    assert(x1e_thermal_pressure_from_state(0) == X1E_OSX_THERMAL_PRESSURE_NOMINAL);
    assert(x1e_thermal_pressure_from_state(1) == X1E_OSX_THERMAL_PRESSURE_MODERATE);
    assert(x1e_thermal_pressure_from_state(2) == X1E_OSX_THERMAL_PRESSURE_HEAVY);
    assert(x1e_thermal_pressure_from_state(3) == X1E_OSX_THERMAL_PRESSURE_TRAPPING);
    assert(x1e_thermal_pressure_from_state(99) == X1E_OSX_THERMAL_PRESSURE_TRAPPING);
    assert(x1e_thermal_pressure_from_state(3) != X1E_OSX_THERMAL_PRESSURE_SLEEPING);

    assert(!x1e_thermal_pressure_should_post(X1E_OSX_THERMAL_PRESSURE_NOMINAL, X1E_THERMAL_PRESSURE_UNKNOWN));
    assert(!x1e_thermal_pressure_should_post(X1E_OSX_THERMAL_PRESSURE_NOMINAL, X1E_OSX_THERMAL_PRESSURE_NOMINAL));
    assert(x1e_thermal_pressure_should_post(X1E_THERMAL_PRESSURE_UNKNOWN, X1E_OSX_THERMAL_PRESSURE_NOMINAL));
    assert(x1e_thermal_pressure_should_post(X1E_OSX_THERMAL_PRESSURE_NOMINAL, X1E_OSX_THERMAL_PRESSURE_TRAPPING));

    // LPM ON from AUTO(0) -> writes LOW_POWER(3) and claims ownership.
    int next = -1;
    bool owns = false;
    assert(x1e_lpm_next_power_profile(true, X1E_PROFILE_AUTO, false, &next, &owns));
    assert(next == X1E_PROFILE_LOW_POWER && owns);

    // LPM OFF while daemon still owns LOW_POWER(3) -> restores AUTO(0).
    assert(x1e_lpm_next_power_profile(false, X1E_PROFILE_LOW_POWER, true, &next, &owns));
    assert(next == X1E_PROFILE_AUTO && !owns);

    // LPM OFF after user manually switched to PERF(1) -> does NOT clobber user override.
    next = -1;
    assert(!x1e_lpm_next_power_profile(false, X1E_PROFILE_PERF, true, &next, &owns));
    assert(!owns);

    // LPM OFF when daemon never owned it -> does NOT overwrite user's manual LOW_POWER(3).
    assert(!x1e_lpm_next_power_profile(false, X1E_PROFILE_LOW_POWER, false, &next, &owns));
    assert(!owns);

    // LPM ON when already LOW_POWER(3) -> claims ownership without redundant write.
    assert(!x1e_lpm_next_power_profile(true, X1E_PROFILE_LOW_POWER, false, &next, &owns));
    assert(owns);

    printf("PASS: test_thermal_notify_map\n");
    return 0;
}
