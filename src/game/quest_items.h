// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.
#pragma once

#include "coop/coop.h"

#include <cstdint>
#include <map>

namespace game
{
    bool IsSharedQuestItem(uint32_t itemId);

    class QuestItems
    {
    public:
        void Update(coop::Coop& coop, uint32_t now);
        void Forget();

    private:
        std::map<uint32_t, int> m_last;
        std::map<uint32_t, uint32_t> m_ownUntil;
        bool m_hostListApplied = false;
        uint32_t m_nextLook = 0;
        uint32_t m_nextResend = 0;
    };
}
