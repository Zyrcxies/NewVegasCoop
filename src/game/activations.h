// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#pragma once

#include "coop/activator_uses.h"
#include "coop/coop.h"

#include <cstdint>
#include <string>
#include <vector>

class TESObjectREFR;
namespace game
{
    class Progress;

    class Activations
    {
    public:
        void Install(coop::Coop& coop, Progress& progress);
        void Update(uint32_t now);

    private:
        void Replay(const net::ActivatorUse& use);
        bool Ours(uint32_t id);
        bool HostsQuest(uint32_t quest);
        void RunQuestCommands(uint32_t now);
        coop::Coop* m_coop = nullptr;
        Progress* m_progress = nullptr;
        std::vector<std::string> m_loadOrder;
        bool m_keeping = false, m_sendingQuestCommands = false;
        coop::QuestCommandGate m_questGate;
        uint32_t m_used = 0, m_replayed = 0, m_refused = 0, m_questRun = 0, m_nextLog = 0;
        struct WatchedVars
        {
            uint32_t until = 0;
            std::vector<std::pair<uint32_t, uint64_t>> last;
        };
        std::map<uint32_t, WatchedVars> m_watchedVars;
        uint32_t m_nextVarsLook = 0, m_varsSent = 0;
        std::map<uint8_t, uint32_t> m_friendSpace;
        std::map<uint32_t, std::vector<std::pair<uint32_t, uint64_t>>> m_npcVars;
        std::vector<TESObjectREFR*> m_npcs;
        uint32_t m_nextNpcVars = 0, m_npcVarsJoins = 0;
        void ShareNpcVars(uint32_t now);
        std::map<uint32_t, uint32_t> m_cellVarsAt;
        void WatchVars(uint32_t ref, uint32_t now);
    };
}
