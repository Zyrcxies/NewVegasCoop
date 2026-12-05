// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#pragma once

#include <map>

#include <cstdint>

namespace coop
{
    class TalkLock
    {
    public:
        bool Report(uint8_t player, bool talking, uint32_t npc)
        {
            if (!talking)
            {
                Left(player);
                return true;
            }
            if (!MayTalk(player, npc))
                return false;
            m_talking[player] = npc;
            return true;
        }
        void Set(uint8_t player, bool talking, uint32_t npc)
        {
            if (talking)
                m_talking[player] = npc;
            else
                m_talking.erase(player);
        }
        void Left(uint8_t player) { m_talking.erase(player); }
        void Clear() { m_talking.clear(); }
        bool Busy() const { return !m_talking.empty(); }
        bool IsTalking(uint8_t player) const { return m_talking.count(player) != 0; }
        uint32_t NpcOf(uint8_t player) const
        {
            auto it = m_talking.find(player);
            return it == m_talking.end() ? 0 : it->second;
        }
        int TalkerOf(uint32_t npc, uint8_t besides) const
        {
            if (!npc)
                return -1;
            for (auto& [player, with] : m_talking)
                if (player != besides && with == npc)
                    return player;
            return -1;
        }
        bool MayTalk(uint8_t player, uint32_t npc) const { return TalkerOf(npc, player) < 0; }
        const std::map<uint8_t, uint32_t>& All() const { return m_talking; }

    private:
        std::map<uint8_t, uint32_t> m_talking;
    };
}
