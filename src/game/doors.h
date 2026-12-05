// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#pragma once

#include "coop/coop.h"

#include <cstdint>
#include <map>
#include <vector>

namespace game
{
    class Doors
    {
    public:
        void Update(coop::Coop& coop, uint32_t now);
        void Forget();

    private:
        std::vector<uint32_t> m_refs;
        void UpdateTerminals(coop::Coop& coop, uint32_t now, bool host);
        std::vector<uint32_t> m_terminals;
        std::map<uint32_t, net::TerminalState> m_terminalKnown;
        std::map<uint32_t, uint32_t> m_terminalOwnUntil;
        uint32_t m_nextTerminalResend = 0, m_terminalChanges = 0;
        const void* m_cell = nullptr;
        uint32_t m_farSeen = 0;
        uint32_t m_nextList = 0, m_nextLook = 0;
        double m_lookMs = 0, m_listMs = 0;
        uint32_t m_looks = 0, m_lists = 0, m_applied = 0, m_nextLog = 0;
    };
}
