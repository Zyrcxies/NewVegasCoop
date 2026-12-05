// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#include "game/far_interior.h"
#include "game/activations.h"

#include "coop/clock.h"
#include "coop/quests.h"
#include "game/game.h"
#include "game/progress.h"
#include "log.h"

#include "nvse/GameForms.h"
#include "nvse/GameObjects.h"

#include <map>

namespace game
{
    namespace
    {
        constexpr uint32_t kHoldRewardsMs = 3000;

        const char* QuestCommandName(net::QuestCommandKind kind)
        {
            switch (kind)
            {
            case net::QuestCommandKind::SetStage: return "SetStage";
            case net::QuestCommandKind::ShowObjective: return "SetObjectiveDisplayed";
            case net::QuestCommandKind::CompleteObjective: return "SetObjectiveCompleted";
            case net::QuestCommandKind::CompleteQuest: return "CompleteQuest";
            }
            return "?";
        }
    }

    void Activations::Install(coop::Coop& coop, Progress& progress)
    {
        m_coop = &coop;
        m_progress = &progress;
    }

    bool Activations::Ours(uint32_t id)
    {
        if (m_loadOrder.empty())
            m_loadOrder = LoadOrder();
        return coop::HostRunsQuestsOf(id, m_loadOrder, m_coop->QuestMods());
    }

    void Activations::ShareNpcVars(uint32_t now)
    {
        if (!coop::IsDue(now, m_nextNpcVars))
            return;
        m_nextNpcVars = now + 1000;
        if (m_npcVarsJoins != m_coop->Joins() || m_npcVars.size() > 2048)
            m_npcVars.clear();
        m_npcVarsJoins = m_coop->Joins();
        if (m_coop->Remotes().empty())
            return;
        NearbyActors(m_npcs);
        size_t sent = 0;
        std::vector<std::pair<uint32_t, uint64_t>> vars;
        for (TESObjectREFR* npc : m_npcs)
        {
            uint32_t ref = RefId(npc);
            if (npc == Player() || net::IsMadeWhilePlaying(ref) || sent >= 32)
                continue;
            vars.clear();
            ReadRefVars(npc, vars);
            if (vars.empty())
                continue;
            auto& last = m_npcVars[ref];
            if (last == vars)
                continue;
            last = vars;
            m_coop->SendRefVars(net::RefVars{ref, vars});
            ++sent;
        }
    }

    void Activations::WatchVars(uint32_t ref, uint32_t now)
    {
        if (m_watchedVars.size() >= 64 && !m_watchedVars.count(ref))
            return;
        m_watchedVars[ref].until = now + 60000;
    }

    void Activations::Replay(const net::ActivatorUse& use)
    {
        bool host = m_coop->GetRole() == coop::Role::Host;
        std::string who = m_coop->NameOf(use.player);
        TESObjectREFR* ref = Ours(use.ref) ? LookupRef(use.ref) : nullptr;
        bool ok = UsedLikeActivator(ref);
        if (ok && ref->baseForm->typeID == kFormType_TESObjectACTI &&
            *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(ref->baseForm) + 0x80))
        {
            LOG_DEBUG("Activations: %s drank from %08X (a water source): theirs alone, not replayed", who.c_str(), use.ref);
            return;
        }
        if (ok && host)
        {
            coop::Pose them, it;
            ok = m_coop->PlayerPose(use.player, them) && GetPose(ref, it) && coop::Within(them, it, LoadedReach());
        }
        if (!ok)
        {
            ++m_refused;
            LOG_WARN("Activations: %s used %08X: not an activator %shere; not run", who.c_str(), use.ref,
                host ? "near them " : "");
            return;
        }
        std::vector<Item> before, after;
        bool counted = Contents(Player(), before);
        int32_t xp = PlayerXp(), karma = PlayerKarma();
        HoldRewardsFrom(ref, kHoldRewardsMs);
        HoldPlayerEffects(true);
        DialogueLineRunning(true);
        ActivateAsPlayer(ref);
        DialogueLineRunning(false);
        HoldPlayerEffects(false);
        ++m_replayed;
        int putBack = 0;
        if (counted && Contents(Player(), after))
        {
            std::map<uint32_t, int32_t> change;
            for (const Item& i : after)
                change[i.id] += i.count;
            for (const Item& i : before)
                change[i.id] -= i.count;
            for (auto& [id, delta] : change)
                if (delta)
                {
                    ChangeItem(Player(), id, -delta);
                    ++putBack;
                }
        }
        int gear = GiveBackAfterReplay();
        int32_t gainedXp = PlayerXp() - xp, gainedKarma = PlayerKarma() - karma;
        if ((gainedXp || gainedKarma) && m_progress)
        {
            m_progress->Expect(gainedXp, gainedKarma);
            LOG_WARN("Activations: %s's use still gave us %d XP, %d karma (kept, not shared)", who.c_str(), gainedXp,
                gainedKarma);
        }
        LOG_INFO("Activations: %s used %08X; ours activated as our player (%d item kinds put back, %d gear lockers' "
            "give-backs done for ours)", who.c_str(), use.ref, putBack, gear);
        if (host)
            m_coop->SendActivatorUse(use);
    }

    bool Activations::HostsQuest(uint32_t quest)
    {
        return Ours(quest) && !coop::IsPerPlayerQuest(quest, m_loadOrder);
    }

    void Activations::RunQuestCommands(uint32_t now)
    {
        for (const coop::Coop::QuestCommandFrom& q : m_coop->TakeQuestCommands())
        {
            const net::QuestCommand& c = q.command;
            std::string who = m_coop->NameOf(q.playerId);
            const char* skipped = nullptr;
            bool done = false;
            if (!HostsQuest(c.quest))
                skipped = "not a quest the host runs";
            else if (!m_questGate.Take(q.playerId, now))
                skipped = "too many this second";
            else
                done = RunQuestCommand(c, &skipped);
            if (done)
                ++m_questRun;
            else
                ++m_refused;
            LOG_INFO("Quests: %s's object script did %s %08X %u %u: %s", who.c_str(), QuestCommandName(c.kind),
                c.quest, c.number, c.on, done ? "done here" : skipped ? skipped : "the game didn't");
        }
    }

    void Activations::Update(uint32_t now)
    {
        if (!m_coop)
            return;
        bool in = m_coop->InGame();
        bool friendIn = in && m_coop->GetRole() == coop::Role::Friend;
        if (in != m_keeping)
        {
            KeepActivations(in);
            m_keeping = in;
        }
        if (friendIn != m_sendingQuestCommands)
        {
            if (friendIn)
                SendQuestCommandsOf([this](uint32_t quest) { return HostsQuest(quest); });
            else
                SendQuestCommandsOf(nullptr);
            m_sendingQuestCommands = friendIn;
        }
        if (!in)
            return;
        if (friendIn)
            for (const net::QuestCommand& c : TakeQuestCommands())
                m_coop->SendQuestCommand(c);
        else if (m_coop->GetRole() == coop::Role::Host)
            RunQuestCommands(now);
        UpdateOwnUseLock(now, InDialogue());
        bool host = m_coop->GetRole() == coop::Role::Host;
        for (uint32_t ref : TakeActivations())
        {
            if (!Ours(ref))
                continue;
            ++m_used;
            LOG_INFO("Activations: we used %08X", ref);
            m_coop->SendActivatorUse({0, ref});
            if (host)
                WatchVars(ref, now);
        }
        for (const net::ActivatorUse& use : m_coop->TakeActivatorUses())
        {
            Replay(use);
            if (host)
                WatchVars(use.ref, now);
        }
        if (host && coop::IsDue(now, m_nextVarsLook))
        {
            m_nextVarsLook = now + 500;
            for (auto it = m_watchedVars.begin(); it != m_watchedVars.end();)
            {
                TESObjectREFR* ref = LookupRef(it->first);
                if (!ref || static_cast<int32_t>(now - it->second.until) >= 0)
                {
                    it = m_watchedVars.erase(it);
                    continue;
                }
                std::vector<std::pair<uint32_t, uint64_t>> vars;
                ReadRefVars(ref, vars);
                if (!vars.empty() && vars != it->second.last)
                {
                    it->second.last = vars;
                    m_coop->SendRefVars(net::RefVars{it->first, vars});
                    ++m_varsSent;
                    LOG_DEBUG("Activations: %08X's script variables changed; sent to the friends (%zu)", it->first,
                        vars.size());
                }
                ++it;
            }
        }
        if (host)
        {
            ShareNpcVars(now);
            coop::Pose me;
            bool haveMe = GetPose(Player(), me);
            for (const auto& [id, remote] : m_coop->Remotes())
            {
                coop::Pose at;
                if (!haveMe || !remote.motion.Newest(at))
                    continue;
                auto seen = m_friendSpace.find(id);
                if ((seen == m_friendSpace.end() || seen->second != at.space) &&
                    (at.space == me.space || IsInteriorPlace(at.space)))
                    m_cellVarsAt[at.space] = now + 3000, m_npcVars.clear();
                m_friendSpace[id] = at.space;
            }
            for (auto it = m_friendSpace.begin(); it != m_friendSpace.end();)
                it = m_coop->Remotes().count(it->first) ? std::next(it) : m_friendSpace.erase(it);
            for (auto due = m_cellVarsAt.begin(); due != m_cellVarsAt.end();)
            {
                if (!coop::IsDue(now, due->second))
                {
                    ++due;
                    continue;
                }
                uint32_t space = due->first;
                due = m_cellVarsAt.erase(due);
                size_t sent = 0;
                std::vector<std::pair<uint32_t, uint64_t>> vars;
                for (uint32_t id : ScriptedObjectsIn(space, 96))
                {
                    vars.clear();
                    ReadRefVars(LookupRef(id), vars);
                    if (vars.empty())
                        continue;
                    m_coop->SendRefVars(net::RefVars{id, vars});
                    ++sent;
                }
                if (sent)
                    LOG_INFO("Activations: a friend came into a place we run; sent the script variables of %zu objects here",
                        sent);
            }
        }
        if (!host)
            for (const net::RefVars& m : m_coop->TakeRefVars())
                if (TESObjectREFR* ref = LookupRef(m.ref))
                {
                    WriteRefVars(ref, m.vars);
                    LOG_DEBUG("Activations: %08X's script variables set to the host's (%zu)", m.ref, m.vars.size());
                }
        if (coop::IsDue(now, m_nextLog))
        {
            if (m_nextLog && (m_used || m_replayed || m_refused || m_questRun))
                LOG_INFO("Activations: %u used here, %u run for others, %u friends' quest commands run, %u refused",
                    m_used, m_replayed, m_questRun, m_refused);
            m_nextLog = now + 60000;
            m_used = m_replayed = m_refused = m_questRun = 0;
        }
    }
}
