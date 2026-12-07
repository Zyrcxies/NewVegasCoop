// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#pragma once

#include <cstdint>

namespace coop
{
    enum class RollMatch { Unknown, Same, Different };

    inline RollMatch CompareRolls(uint32_t hostRoll, uint32_t ourRoll)
    {
        if (!hostRoll || !ourRoll)
            return RollMatch::Unknown;
        return hostRoll == ourRoll ? RollMatch::Same : RollMatch::Different;
    }

    struct CopyRecipe
    {
        uint32_t from = 0;
        uint32_t withRoll = 0;
    };
    inline CopyRecipe MakeCopyFrom(uint32_t base, uint32_t hostRoll, bool baseTakesFromList)
    {
        if (!hostRoll)
            return {base, 0};
        if (base && baseTakesFromList)
            return {base, hostRoll};
        return {hostRoll, 0};
    }
}
