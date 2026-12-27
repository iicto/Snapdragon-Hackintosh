// Host ASan/UBSan unit test for X1ETsens.h sleep lower/upper interrupt masking.
#include "X1ETsens.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int main()
{
    using namespace x1e_tsens;

    alignas(64) uint8_t page[4][kTmSize] = {};
    uint32_t saved[4] = {};

    for (uint32_t c = 0; c < kNumControllers; ++c) {
        auto *maskReg = reinterpret_cast<volatile uint32_t *>(page[c] + kTmUpLowIntMask);
        auto *clrReg  = reinterpret_cast<volatile uint32_t *>(page[c] + kTmUpLowIntClear);
        auto *critReg = reinterpret_cast<volatile uint32_t *>(page[c] + kTmCriticalIntMask);
        *maskReg = 0x00030005u + c;
        *clrReg  = 0x12345678u;
        *critReg = 0xA5A50000u | c; // hardware critical protection MUST remain untouched

        assert(applySuspendMask(page[c], &saved[c], kSensorsPerController, true));
        assert(saved[c] == (0x00030005u + c));
        assert(*maskReg == 0xFFFFFFFFu);
        // Clear register must have been pulsed back to 0
        assert(*clrReg == 0u);
        // Critical mask MUST NEVER be modified
        assert(*critReg == (0xA5A50000u | c));

        // Restore must bring back exact saved mask
        restoreSuspendMask(page[c], saved[c]);
        assert(*maskReg == saved[c]);
        assert(*critReg == (0xA5A50000u | c));
    }

    // Partial sensor count & maskUpper=false check
    auto sm = suspendMask(0x00010000u, 8u, false);
    assert(sm.clearBits == 0x000000FFu);
    assert(sm.mask == 0x000100FFu);

    auto smBoth = suspendMask(0u, 12u, true);
    assert(smBoth.clearBits == 0x0FFF0FFFu);
    assert(smBoth.mask == 0x0FFF0FFFu);

    puts("test_tsens_suspend: all assertions passed");
    return 0;
}
