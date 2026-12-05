// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#include "game/quest_items.h"

#include "coop/clock.h"
#include "game/game.h"
#include "log.h"

#include "nvse/GameForms.h"

namespace game
{
    namespace
    {
        constexpr uint32_t kQuestItemFlag = 0x400;
        constexpr uint32_t kLookEveryMs = 1000;
        constexpr uint32_t kResendEveryMs = 5000;
        constexpr uint32_t kOwnHoldMs = 15000;

        bool IsShared(const TESForm* form)
        {
            return (form->flags & kQuestItemFlag) && (form->refID >> 24) != 0xFF;
        }

        std::map<uint32_t, int> OurQuestItems(TESObjectREFR* player)
        {
            std::map<uint32_t, int> out;
            std::vector<Item> items;
            if (!Contents(player, items))
                return out;
            for (const Item& i : items)
                if (TESForm* form = LookupForm(i.id); form && IsShared(form) && i.count > 0)
                    out[i.id] += i.count;
            return out;
        }

        void SetCount(TESObjectREFR* player, uint32_t item, int have, int want, const char* why)
        {
            if (have == want)
                return;
            ChangeItem(player, item, want - have);
            LOG_INFO("Quest items: %s (%08X) %d -> %d (%s)", ItemName(item).c_str(), item, have, want, why);
        }
    }

    bool IsSharedQuestItem(uint32_t itemId)
    {
        const TESForm* form = LookupForm(itemId);
        return form && IsShared(form);
    }

    void QuestItems::Forget()
    {
        m_last.clear();
        m_ownUntil.clear();
        m_hostListApplied = false;
        m_nextLook = 0;
        m_nextResend = 0;
    }

    void QuestItems::Update(coop::Coop& coop, uint32_t now)
    {
        TESObjectREFR* player = Player();
        if (!coop.InGame() || !player)
        {
            Forget();
            coop.TakeQuestItems();
            return;
        }
        bool host = coop.GetRole() == coop::Role::Host;
        std::vector<net::QuestItems> heard = coop.TakeQuestItems();
        if (heard.empty() && !coop::IsDue(now, m_nextLook))
            return;
        m_nextLook = now + kLookEveryMs;
        if (InventoryBusy(player))
            return;
        std::map<uint32_t, int> ours = OurQuestItems(player);

        if (host)
        {
            for (const net::QuestItems& m : heard)
                for (const auto& [item, n] : m.items)
                    if (TESForm* form = LookupForm(item); form && IsShared(form) && ours[item] < n)
                    {
                        SetCount(player, item, ours[item], n, "a friend's player got it");
                        ours[item] = n;
                    }
            std::erase_if(ours, [](const auto& kv) { return kv.second <= 0; });
            if (ours != m_last || coop::IsDue(now, m_nextResend))
            {
                m_nextResend = now + kResendEveryMs;
                m_last = ours;
                net::QuestItems list;
                for (const auto& [item, n] : ours)
                    list.items.emplace_back(item, static_cast<uint16_t>(n > 0xFFFF ? 0xFFFF : n));
                coop.SendQuestItems(list);
            }
            return;
        }

        net::QuestItems got;
        for (const auto& [item, n] : ours)
        {
            if (!m_hostListApplied)
                break;
            auto last = m_last.find(item);
            if (last == m_last.end() || last->second < n)
            {
                got.items.emplace_back(item, static_cast<uint16_t>(n > 0xFFFF ? 0xFFFF : n));
                m_ownUntil[item] = now + kOwnHoldMs;
                LOG_INFO("Quest items: our player got %s (%08X, %d); sent to the host", ItemName(item).c_str(), item, n);
            }
        }
        if (!got.items.empty())
            coop.SendQuestItems(got);
        std::erase_if(m_ownUntil, [&](const auto& kv) { return coop::IsDue(now, kv.second); });

        if (!heard.empty())
        {
            std::map<uint32_t, int> hosts;
            for (const auto& [item, n] : heard.back().items)
                hosts[item] = n;
            for (const auto& [item, n] : hosts)
            {
                if (m_ownUntil.count(item) && ours[item] >= n)
                {
                    if (ours[item] == n)
                        m_ownUntil.erase(item);
                    continue;
                }
                if (TESForm* form = LookupForm(item); form && IsShared(form))
                {
                    SetCount(player, item, ours[item], n, "as the host's player has it");
                    ours[item] = n;
                }
            }
            for (auto& [item, n] : ours)
                if (n > 0 && !hosts.count(item) && !m_ownUntil.count(item))
                {
                    SetCount(player, item, n, 0, "the host's player doesn't have it");
                    n = 0;
                }
            m_hostListApplied = true;
        }
        std::erase_if(ours, [](const auto& kv) { return kv.second <= 0; });
        m_last = ours;
    }
}
