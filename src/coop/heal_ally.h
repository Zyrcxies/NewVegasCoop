// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#pragma once

#include <cstdint>

#include "balance.h"

namespace coop
{
    constexpr uint32_t kStimpak = 0x00015169;
    constexpr uint32_t kSuperStimpak = 0x000CCEF2;
    constexpr uint32_t kHealHoldMs = 2000;
    constexpr uint32_t kHealGapMs = 1000;
    constexpr uint32_t kFastMetabolism = 0x00094EBF;

    inline bool IsHealItem(uint32_t item) { return item == kStimpak || item == kSuperStimpak; }

    inline float HealBase(uint32_t item, bool fastMetabolism, bool balanced = false)
    {
        for (const HealEffect& e : kHealEffects)
            if (e.item == item && e.gameSeconds == 0 && e.gameHealth == (item == kStimpak ? (fastMetabolism ? 36 : 30) :
                    item == kSuperStimpak ? (fastMetabolism ? 72 : 60) : -1))
                return static_cast<float>(balanced ? e.health : e.gameHealth);
        return 0;
    }

    inline float HealAmount(uint32_t item, int medicine, bool fastMetabolism, bool balanced = false)
    {
        if (medicine < 0)
            medicine = 0;
        if (medicine > 100)
            medicine = 100;
        return HealBase(item, fastMetabolism, balanced) * (1.0f + medicine * 0.02f);
    }

    inline float HealCorrection(uint32_t item, int giverMedicine, bool giverFast, int myMedicine, bool myFast,
        bool balanced = false)
    {
        return HealAmount(item, giverMedicine, giverFast, balanced) - HealAmount(item, myMedicine, myFast, balanced);
    }
}
