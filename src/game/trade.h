// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace coop { class Coop; }

namespace game
{
    class StandIns;

    class Trade
    {
    public:
        void Update(coop::Coop& coop, const StandIns& standIns, uint32_t now);
        std::string Open(coop::Coop& coop, int playerId, uint32_t now);

    private:
        void Close(coop::Coop& coop);
        void TakeGifts(coop::Coop& coop);

        uint32_t m_box = 0;
        int m_to = -1;
        std::string m_toName;
        uint32_t m_openedAt = 0;
        bool m_seenOpen = false;
        int m_tapFor = -1;
        uint32_t m_tapAt = 0;
        bool m_pressed = false;
        uint32_t m_pressedAt = 0, m_heldMs = 0;
    };
}
