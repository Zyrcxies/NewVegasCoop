// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#include "game/npcs.h"
#include "game/far_interior.h"
#include "game/far_cells.h"
#include "game/inspector.h"
#include "game/ragdoll.h"

#include "coop/copy_kill.h"
#include "coop/levelled_roll.h"
#include "coop/npc_share.h"

#include "coop/clock.h"
#include "game/addresses.h"
#include "game/game.h"
#include "game/internal.h"
#include "game/standins.h"
#include "log.h"

#include "nvse/GameObjects.h"
#include "nvse/GameForms.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <windows.h>

namespace game
{
    namespace
    {
        constexpr uint32_t kStatsEveryMs = 30000;
        constexpr uint32_t kPuppetStatsEveryMs = 30000;
        float ShowDistance() { return LoadedReach() - 192; }
        constexpr float kShowMargin = 800;
        constexpr uint32_t kBringEveryMs = 1000;
        constexpr uint32_t kBodyRereadMs = 2000;
        constexpr uint32_t kGearEveryMs = 2000;
        constexpr uint32_t kMaxDressings = 3;
        constexpr uint32_t kGunCheckEveryMs = 1000;
        constexpr uint32_t kMakeEveryMs = 250;
        constexpr uint32_t kSettleMs = 1500;
        constexpr uint32_t kReviveAfterMs = 2000;
        constexpr uint32_t kReviveEveryMs = 3000;
        constexpr uint32_t kWeaponCheckEveryMs = 2000;
        constexpr uint32_t kMaxWeaponGifts = 2;
        constexpr uint32_t kMaxGiftsPerCopy = 10;
        constexpr size_t kMaxTakeBacks = 64;
        constexpr uint32_t kSitCheckEveryMs = 250;
        constexpr uint32_t kSeatRetryMs = 3000;
        constexpr uint32_t kSeatStuckMs = 8000;
        constexpr uint32_t kSitStartsMs = 1500;      // a sit that hasn't started by then won't
        constexpr uint32_t kAfterExitMs = 400;
        constexpr uint32_t kSettledMs = 500;
        constexpr uint32_t kPushWaitMs = 200;
        constexpr float kOwnPushNear = 150.0f;
        constexpr uint32_t kEaseTurnsMs = 1500;
        constexpr uint32_t kSeatLoopMs = 1500;   // seated without its seat's loop for that long: sat down again
        constexpr int kMakesPerFrame = 3;
        constexpr uint32_t kSwitchOnAfterMs = 3000;
        constexpr uint32_t kSwitchOnHeardMs = 1000;
        constexpr uint32_t kSwitchOnEveryMs = 3000;
        constexpr uint32_t kMaxSwitchOns = 5;
        constexpr uint32_t kHoldLookEveryMs = 250;
        constexpr uint32_t kAloneHideMs = 4000;

        double MsSince(const LARGE_INTEGER& start)
        {
            LARGE_INTEGER now, freq;
            QueryPerformanceCounter(&now);
            QueryPerformanceFrequency(&freq);
            return 1000.0 * static_cast<double>(now.QuadPart - start.QuadPart) / static_cast<double>(freq.QuadPart);
        }

        float Clamp(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

        uint32_t RolledAs(TESObjectREFR* actor)
        {
            BaseInfo b = DescribeBase(actor);
            bool actorBase = b.leveledActorType == layout::kFormTypeNpc || b.leveledActorType == layout::kFormTypeCreature;
            return actorBase && !net::IsMadeWhilePlaying(b.leveledActor) ? b.leveledActor : 0;
        }
    }

    void Npcs::Share(coop::Coop& coop, uint32_t now, const coop::Pose& myPose, const StandIns& standIns)
    {
        AnswerSpotAsks(coop);
        Pushes(coop, now, true);
        if (coop.Remotes().empty())
        {
            m_watched.clear();
            for (const auto& [ref, ours] : m_talkHeld)
                if (TESObjectREFR* actor = LookupRef(ref); ours && actor && IsActor(actor))
                    SetRestrained(actor, false);
            m_talkHeld.clear();
            return;
        }
        if (!coop::IsDue(now, m_nextShare))
            return;
        m_nextShare = now + coop::kPoseIntervalMs;
        LARGE_INTEGER start;
        QueryPerformanceCounter(&start);
        for (const net::NpcPile& pile : coop.TakePiles())
        {
            TESObjectREFR* actor = LookupRef(pile.ref);
            Watched& w = m_watched[pile.ref];
            if (!actor || !IsActor(actor) || !IsDead(actor) || w.pile)
                continue;
            MakePile(actor, pile.kind);
            w.pile = pile.kind;
            if (!w.diedAt)
                w.diedAt = now;
            LOG_DEBUG("NPCs: %s (%08X) turned to %s in a friend's game: here too", Name(actor), pile.ref,
                pile.kind == net::kPileGoo ? "goo" : "ash");
        }

        NearbyActors(m_nearby);
        std::vector<coop::Pose> players{myPose};
        for (const auto& [id, remote] : coop.Remotes())
            if (coop::Pose p; remote.motion.Sample(now, p) && (p.space == myPose.space || InRunPlace(p.space, p.x, p.y)))
                players.push_back(p);
        auto nearestPlayer = [&players](const coop::Pose& at) {
            float nearest = 3.0e38f;
            for (const coop::Pose& p : players)
                if (p.space == at.space)
                    nearest = (std::min)(nearest, std::hypot(at.x - p.x, at.y - p.y));
            return nearest;
        };
        std::vector<std::pair<std::pair<bool, float>, std::pair<uint32_t, net::NpcState>>> found;
        std::map<uint32_t, Watched> watched;
        uint32_t notShared = 0, elsewhere = 0;
        LARGE_INTEGER actorStart = start;
        TESObjectREFR *timed = nullptr, *slowest = nullptr;
        double slowestMs = 0;
        auto timeNext = [&](TESObjectREFR* next) {
            if (timed && MsSince(actorStart) > slowestMs)
            {
                slowestMs = MsSince(actorStart);
                slowest = timed;
            }
            QueryPerformanceCounter(&actorStart);
            timed = next;
        };
        for (TESObjectREFR* actor : m_nearby)
        {
            timeNext(actor);
            uint32_t ref = RefId(actor);
            coop::Pose at;
            uint32_t base = 0;
            if (net::IsMadeWhilePlaying(ref))
            {
                BaseInfo b = DescribeBase(actor);
                base = b.leveledBase ? b.leveledBase : b.base;
            }
            if (actor == Player() || standIns.IsStandIn(actor) || !net::IsSharedRef(ref) || !IsEnabled(actor) ||
                (net::IsMadeWhilePlaying(ref) && (!base || net::IsMadeWhilePlaying(base))))
            {
                ++notShared;
                continue;
            }
            if (!GetPose(actor, at) || (at.space != myPose.space && !InRunPlace(at.space, at.x, at.y)))
            {
                ++elsewhere;
                continue;
            }
            bool dead = IsDead(actor), down = !dead && IsKnockedOut(actor);
            m_bodies.Share(coop, actor, ref, at, myPose, now);
            Watched w;
            if (auto it = m_watched.find(ref); it != m_watched.end())
                w = it->second;
            uint8_t flags = net::kNpcDead;
            uint8_t seatPhase = net::NpcSeat::kNone;
            if (!dead)
            {
                int sitting = 0;
                NpcStance(actor, flags, sitting);
                if (down)
                    flags |= net::kNpcDown;
                if (sitting)
                    flags |= net::kNpcSitting;
                SeatState seat = ReadSeat(actor);
                seatPhase = seat.phase;
                auto sent = m_sentSeats.find(ref);
                SeatState was = sent == m_sentSeats.end() ? SeatState{} : sent->second;
                if (was.seat != seat.seat || was.index != seat.index || was.phase != seat.phase)
                {
                    coop.SendNpcSeat(net::NpcSeat{ref, seat.seat, seat.index, seat.phase});
                    if (seat.seat)
                        m_sentSeats[ref] = seat;
                    else
                        m_sentSeats.erase(ref);
                }
                if (!down && KnockedState(actor) != 0)
                    flags |= net::kNpcKnocked;
            }
            bool weaponOut = !dead && !down && (flags & coop::Pose::kWeaponOut);
            int shots = -1;
            if (!dead && !down && (weaponOut || coop::IsDue(now, w.nextGunCheck)))
            {
                if (weaponOut && !w.weaponWasOut)
                    w.gun.rounds = -1;
                shots = CountShots(actor, w.gun);
                w.isGun = shots >= 0;
                w.nextGunCheck = now + kGunCheckEveryMs;
            }
            else if (!dead && !down)
                shots = w.isGun ? 0 : -1;
            w.weaponWasOut = weaponOut;
            float maxHealth = MaxHealth(actor);
            net::NpcState n{ref, at.x, at.y, at.z, at.heading, flags, dead ? uint16_t(0) : MovementFlags(actor),
                dead ? 0.0f : Clamp(std::round(Health(actor)), -net::kMaxHealth, net::kMaxHealth),
                maxHealth > 0 ? Clamp(maxHealth, 1, net::kMaxHealth) : 1, dead ? 0 : PlayingIdle(actor),
                w.gun.weapon};
            if ((n.idle >> 24) == 0xFF)
                n.idle = 0;
            // sitting down and getting up play by themselves in the other games
            if (seatPhase == net::NpcSeat::kSittingDown || seatPhase == net::NpcSeat::kGettingUp)
                w.seatMoveIdle = n.idle;
            if (n.idle && n.idle == w.seatMoveIdle)
                n.idle = 0;
            if ((n.weapon >> 24) == 0xFF)
                n.weapon = 0;
            n.base = base;
            n.rolled = RolledAs(actor);
            if (dead)
            {
                uint16_t gone = GoneLimbsMask(actor);
                if (gone != w.limbs)
                {
                    w.limbs = gone;
                    w.exploded = ExplodedLimbs(actor) & gone;
                }
                n.limbs = w.limbs;
                n.exploded = w.exploded;
                if (!w.diedAt)
                    w.diedAt = now;
                if (!w.pile && now - w.diedAt < 4000)
                    w.pile = PileKind(actor);
                n.pile = w.pile;
                if (coop::IsDue(now, w.nextLootAt))
                {
                    w.nextLootAt = now + kBodyRereadMs + ref % 512;
                    std::vector<Item> items;
                    if (Contents(actor, items))
                    {
                        std::vector<net::ItemCount> list;
                        for (const Item& i : items)
                            list.push_back({i.id, i.count, i.health, i.mods});
                        coop.SetBodyContents(ref, std::move(list));
                    }
                }
            }
            else
                w.diedAt = 0, w.pile = 0, w.nextLootAt = 0;
            w.last = n;
            w.lastSpace = at.space;
            w.leftAt = 0;
            found.push_back({{dead, nearestPlayer(at)}, {at.space, n}});
            if (dead)
            {
                watched[ref] = w;
                continue;
            }
            if (coop::IsDue(now, w.nextGearAt))
            {
                w.nextGearAt = now + kGearEveryMs;
                coop.SetNpcGear(ref, WornGear(actor));
            }

            int action = AnimAction(actor);
            bool started = IsAttackAction(action) && w.action != action;
            bool reloads = IsReloadAction(action) && w.action != action;
            bool released = IsThrowRelease(action) && w.action != action;
            uint32_t gunShots = shots >= 0 ? w.shotCounter.Look(started, IsAttackPhase(action),
                static_cast<uint32_t>(shots), reloads) : 0;
            uint8_t count = shots < 0 ? (started ? 1 : 0) : static_cast<uint8_t>(gunShots < 255 ? gunShots : 255);
            w.action = action;
            watched[ref] = w;
            if (count || reloads || released)
            {
                coop.NpcAttacked(ref, count, reloads, released);
                m_attacks += count;
                m_reloads += reloads ? 1 : 0;
            }
        }
        timeNext(nullptr);
        for (const auto& [ref, w] : m_watched)
        {
            if (watched.count(ref) || !w.lastSpace || (w.last.flags & net::kNpcDead))
                continue;
            uint32_t left = w.leftAt ? w.leftAt : now;
            TESObjectREFR* actor = now - left <= kLeftWordMs ? LookupRef(ref) : nullptr;
            if (!actor || !IsActor(actor) || IsDead(actor) || actor == Player() || standIns.IsStandIn(actor))
                continue;
            Watched& keep = watched[ref] = w;
            keep.leftAt = left;
            if (Is3DLoaded(actor))
                continue;
            net::NpcState n = w.last;
            n.x = actor->posX;
            n.y = actor->posY;
            n.z = actor->posZ;
            n.moves = 0;
            if (!w.leftSaid)
                LOG_DEBUG("NPCs: %s (%08X) left what we run, to %.0f, %.0f: its spot sent to friends for a moment",
                    Name(actor), ref, n.x, n.y);
            keep.leftSaid = true;
            found.push_back({{false, 0.0f}, {w.lastSpace, n}});
        }
        {
            std::map<uint32_t, bool> talked;
            for (const auto& [player, npc] : coop.Talk().All())
                if (player != coop.MyPlayerId() && npc)
                    talked[npc] = false;
            for (auto& [ref, ours] : talked)
            {
                auto held = m_talkHeld.find(ref);
                if (held != m_talkHeld.end())
                {
                    ours = held->second;
                    continue;
                }
                TESObjectREFR* actor = LookupRef(ref);
                uint32_t bits = 0;
                if (!actor || !IsActor(actor) || actor == Player() || standIns.IsStandIn(actor) || IsDead(actor) ||
                    IsTeammate(actor) || !AiStateBits(actor, bits) || (bits & 8))
                    continue;
                SetRestrained(actor, true);
                ours = true;
                LOG_INFO("NPCs: %s (%08X) is talking with a friend; held still here meanwhile", Name(actor), ref);
            }
            for (const auto& [ref, ours] : m_talkHeld)
                if (!talked.count(ref) && ours)
                    if (TESObjectREFR* actor = LookupRef(ref); actor && IsActor(actor))
                    {
                        SetRestrained(actor, false);
                        LOG_INFO("NPCs: %s (%08X) done talking with a friend; goes on", Name(actor), ref);
                    }
            m_talkHeld.swap(talked);
        }
        m_watched.swap(watched);
        std::vector<coop::NpcCandidate> candidates;
        for (const auto& f : found)
            candidates.push_back({f.second.first, f.first.first, f.first.second});
        std::vector<net::NpcState> npcs;
        std::vector<uint32_t> spaces;
        for (size_t i : coop::PickNpcs(candidates, coop::kMaxSharedNpcs))
        {
            spaces.push_back(found[i].second.first);
            npcs.push_back(found[i].second.second);
        }
        if (found.size() > coop::kMaxSharedNpcs && coop::IsDue(now, m_nextCapNote))
        {
            m_nextCapNote = now + 30000;
            std::map<uint32_t, std::pair<int, int>> byPlace;
            for (const auto& f : found)
                ++byPlace[f.second.first].first;
            for (uint32_t space : spaces)
                ++byPlace[space].second;
            std::string places;
            for (const auto& [space, n] : byPlace)
            {
                char part[64];
                snprintf(part, sizeof(part), "%s%08X %d of %d", places.empty() ? "" : ", ", space, n.second, n.first);
                places += part;
            }
            LOG_INFO("NPCs: %zu near the group, more than the %zu shared at once; each place gets its share (%s)",
                found.size(), coop::kMaxSharedNpcs, places.c_str());
        }
        if (found.empty() != m_foundNone)
        {
            m_foundNone = found.empty();
            LOG_INFO("NPCs: %s near us (%zu actors: %u players, switched off or ones a friend can't make, %u in "
                "another place; we're in %08X)", m_foundNone ? "no one to share" : "sharing again", m_nearby.size(),
                notShared, elsewhere, myPose.space);
        }
        coop.SetNpcs(myPose.space, std::move(npcs), std::move(spaces));

        double ms = MsSince(start);
        if (ms > 20 && slowest)
            LOG_INFO("NPCs: a look took %.1f ms; the slowest was %08X (%s), %.1f ms", ms, RefId(slowest), Name(slowest),
                slowestMs);
        m_shareMs += ms;
        ++m_shares;
        LogStats(now, found.size());
    }

    void Npcs::CheckDesyncs(coop::Coop& coop, uint32_t now, const coop::Pose& myPose)
    {
        if (coop.GetRole() != coop::Role::Friend || !coop.InGame() || !coop::IsDue(now, m_nextDesyncCheck))
            return;
        m_nextDesyncCheck = now + 1000;
        if (coop::IsDue(now, m_nextDesyncLog))
        {
            if (m_nextDesyncLog)
                LOG_DEBUG("Desync checks: %u looks at NPCs, %u disagreeing (the last 30 s)", m_desyncLooks, m_desyncSeen);
            m_nextDesyncLog = now + 30000;
            m_desyncLooks = m_desyncSeen = 0;
        }
        auto saw = [&](coop::Disagreement d) {
            ++m_desyncSeen;
            coop.SawDesync(d);
        };
        const float checkDistance = ShowDistance() - 1000;
        constexpr float kPlaceOff = 400;
        for (const auto& [ref, npc] : coop.Npcs())
        {
            coop::Pose host;
            if (now - npc.heardAt > 2000 || !npc.motion.Sample(now, host) || host.space != myPose.space ||
                std::hypot(host.x - myPose.x, host.y - myPose.y) > checkDistance)
                continue;
            ++m_desyncLooks;
            TESObjectREFR* ours = Find(ref);
            if (!ours)
            {
                if (!npc.dead)
                    saw({coop::DesyncKind::Npc, ref, coop::DesyncAspect::There, "not here"});
                continue;
            }
            if (!IsEnabled(ours))
            {
                saw({coop::DesyncKind::Npc, ref, coop::DesyncAspect::There, "switched off here"});
                continue;
            }
            bool dead = IsDead(ours);
            if (dead != npc.dead)
            {
                saw({coop::DesyncKind::Npc, ref, coop::DesyncAspect::Life,
                    dead ? "dead here, alive in the host's game" : "alive here, dead in the host's game"});
                continue;
            }
            if (dead)
                continue;
            coop::Pose at;
            if (GetPose(ours, at))
            {
                float off = std::hypot(at.x - host.x, at.y - host.y);
                if (off > kPlaceOff)
                    saw({coop::DesyncKind::Npc, ref, coop::DesyncAspect::Place,
                        std::to_string(static_cast<int>(off)) + " units from the host's"});
            }
            float health = Health(ours);
            float allowed = npc.maxHealth * 0.25f > 10 ? npc.maxHealth * 0.25f : 10;
            if (npc.maxHealth > 0 && std::fabs(health - npc.health) > allowed)
                saw({coop::DesyncKind::Npc, ref, coop::DesyncAspect::Health, "health " +
                    std::to_string(static_cast<int>(health)) + " here, " + std::to_string(static_cast<int>(npc.health)) +
                    " in the host's game"});
        }
    }

    void Npcs::PutBackStowedFromSave(float range)
    {
        std::vector<TESObjectREFR*> actors;
        ActorsNear(actors, range);
        int fixed = 0;
        for (TESObjectREFR* a : actors)
        {
            float x, y, z;
            coop::Pose at;
            if (!a || IsEnabled(a))
                continue;
            const char* skip = m_stowed.count(RefId(a)) ? "ours now (put away this session)" : !GetPose(a, at) ?
                "no place (no cell?)" : at.z > -15000.0f ? nullptr : !StartingPosition(a, x, y, z) ? "no starting spot" :
                at.z > z - 20000.0f ? "not far below its starting spot" : nullptr;
            if (skip || at.z > -15000.0f)
            {
                if (skip)
                    LOG_DEBUG("NPCs: %s (%08X), switched off at z %.0f: not put back (%s)", Name(a), RefId(a), at.z, skip);
                continue;
            }
            PlaceAt(a, x, y, z);
            ++fixed;
            LOG_INFO("NPCs: %s (%08X) was put away under the world in this save; back on its spot (switched off)",
                Name(a), RefId(a));
        }
        if (fixed || range > 1.0e5f)
            LOG_DEBUG("NPCs: %zu NPCs looked at for ones a save kept under the world; %d put back", actors.size(), fixed);
    }

    void Npcs::AfterLoad(uint32_t now)
    {
        if (InLoadingScreen())
            return;
        if (m_strayLookAt && coop::IsDue(now, m_strayLookAt))
        {
            m_strayLookAt = 0;
            m_nextStrayLook = now + 15000;
            PutBackStowedFromSave(1.0e6f);
        }
        else if (!m_strayLookAt && coop::IsDue(now, m_nextStrayLook))
        {
            m_nextStrayLook = now + 15000;
            PutBackStowedFromSave(20000.0f);
        }
    }

    void Npcs::Update(coop::Coop& coop, uint32_t now, const coop::Pose& myPose, const StandIns& standIns)
    {
        LARGE_INTEGER start;
        QueryPerformanceCounter(&start);
        {
            bool hostNear = coop.SplitZones() && coop.GetRole() == coop::Role::Friend;
            if (!hostNear && coop.GetRole() == coop::Role::Friend)
                if (auto host = coop.Remotes().find(coop::kHostPlayerId); host != coop.Remotes().end())
                {
                    coop::Pose hp;
                    hostNear = host->second.motion.Newest(hp) && hp.space == myPose.space &&
                        std::hypot(hp.x - myPose.x, hp.y - myPose.y) < kHostNearForOwnSpawns;
                }
            SetHostNearForSpawns(hostNear);
        }
        Pushes(coop, now, false);
        UpdateCopies(coop, now, myPose, standIns);
        HoldUnshared(coop, now, myPose, standIns);
        m_updateMs += MsSince(start);
        ++m_updates;
        LogStats(now, coop.Npcs().size());
    }

    void Npcs::Pushes(coop::Coop& coop, uint32_t now, bool host)
    {
        if (coop::IsDue(now, m_nextPushWatch))
        {
            m_nextPushWatch = now + 1000;
            std::vector<TESObjectREFR*> nearby;
            NearbyActors(nearby);
            for (TESObjectREFR* a : nearby)
                WatchPushes(a);
        }
        // pushes: the host's on a shared NPC go to friends, a friend's on a copy to the host
        for (const PushSeen& p : TakePushes())
        {
            TESObjectREFR* actor = LookupRef(p.ref);
            if (!actor || actor == Player() || !net::IsSharedRef(p.ref) || (!host && !m_entries.count(p.ref)))
                continue;
            // a friend sends only pushes from near its own player; others are the host character's shove
            coop::Pose me;
            if (!host && GetPose(Player(), me) && std::hypot(p.x - me.x, p.y - me.y) > kOwnPushNear)
                continue;
            if (!host)
                m_tippedHere.insert(p.ref);
            coop.SendNpcPush(net::NpcPush{p.ref, p.x, p.y, p.z, p.force});
            LOG_DEBUG("NPCs: %s (%08X) was pushed over here (force %.0f); %s", Name(actor), p.ref, p.force,
                host ? "friends' copies too" : "the host's too");
        }
        for (const net::NpcPush& p : coop.TakeNpcPushes())
        {
            TESObjectREFR* actor = LookupRef(p.ref);
            if (!actor || KnockedState(actor) != 0 || !PushLike(actor, p.x, p.y, p.z, p.force))
                continue;   // down already: pushed here first
            if (host)
                coop.SendNpcPush(p);
            else
                m_knockedHere.insert(p.ref);
            LOG_DEBUG("NPCs: %s (%08X) pushed over as in the %s game", Name(actor), p.ref, host ? "friend's" : "host's");
        }
    }

    namespace
    {
        uint32_t PlaceAnywhere(const TESObjectREFR* ref)
        {
            const TESObjectCELL* cell = ref ? ref->parentCell : nullptr;
            if (!cell && ref)
            {
                const void* extra = ExtraOf(ref, kExtraData_PersistentCell);
                cell = extra ? *reinterpret_cast<const TESObjectCELL* const*>(static_cast<const char*>(extra) + 0xC)
                    : nullptr;
            }
            if (!cell)
                return 0;
            return cell->worldSpace ? cell->worldSpace->refID : cell->refID;
        }
    }

    void Npcs::AnswerSpotAsks(coop::Coop& coop)
    {
        for (const coop::Coop::SpotAskFrom& a : coop.TakeNpcSpotAsks())
        {
            std::vector<net::NpcSpot> spots;
            for (uint32_t ref : a.ask.refs)
            {
                net::NpcSpot s;
                s.ref = ref;
                TESObjectREFR* actor = LookupRef(ref);
                if (actor && IsActor(actor) && actor != Player() && (s.space = PlaceAnywhere(actor)) != 0)
                {
                    s.known = true;
                    s.x = actor->posX;
                    s.y = actor->posY;
                    s.z = actor->posZ;
                }
                spots.push_back(s);
            }
            coop.AnswerNpcSpots(a.playerId, spots);
        }
    }

    void Npcs::AskWhereHeldAre(coop::Coop& coop, uint32_t now, const coop::Pose& myPose)
    {
        for (const net::NpcSpot& s : coop.TakeNpcSpots())
        {
            auto h = m_heldActors.find(s.ref);
            TESObjectREFR* actor = h != m_heldActors.end() ? LookupRef(s.ref) : nullptr;
            if (!actor || !IsActor(actor) || !s.known)
                continue;
            coop::Pose there{s.space, s.x, s.y, s.z, 0};
            bool outOfView = s.space != myPose.space ||
                (!IsInteriorPlace(myPose.space) && !IsGridCell(static_cast<int>(std::floor(s.x / 4096.0f)),
                    static_cast<int>(std::floor(s.y / 4096.0f))));
            if (!outOfView)
                continue;
            if (h->second.away)
                continue;
            h->second.puppet.Release(actor);
            h->second.away = true;
            h->second.spot = there;
            bool moved = s.space == myPose.space ? (Move(actor, there), true) : MoveIntoPlace(actor, there);
            LOG_INFO("NPCs: %s (%08X): the host's game has it out of our view (%.0f, %.0f in %08X)%s", Name(actor),
                s.ref, s.x, s.y, s.space, moved ? ": ours goes there too" : "; not a place here: held");
        }
        std::vector<uint32_t> ask;
        for (const auto& [ref, h] : m_heldActors)
        {
            auto asked = m_spotAskedAt.find(ref);
            if (net::IsMadeWhilePlaying(ref) || (asked != m_spotAskedAt.end() && now - asked->second < kSpotAskEveryMs))
                continue;
            if (ask.size() < net::kMaxNpcSpotAsks)
            {
                ask.push_back(ref);
                m_spotAskedAt[ref] = now;
            }
        }
        for (auto it = m_spotAskedAt.begin(); it != m_spotAskedAt.end();)
            it = m_heldActors.count(it->first) ? std::next(it) : m_spotAskedAt.erase(it);
        coop.AskNpcSpots(ask);
    }

    void Npcs::HoldUnshared(coop::Coop& coop, uint32_t now, const coop::Pose& myPose, const StandIns& standIns)
    {
        if (coop.GetRole() != coop::Role::Friend || !coop.InGame())
        {
            if (m_holds.Count())
                ReleaseHolds();
            ShowHiddenUnshared();
            return;
        }
        if (coop::IsDue(now, m_nextHoldLook))
        {
            m_nextHoldLook = now + kHoldLookEveryMs;
            coop::Pose hostPose;
            auto hostRemote = coop.Remotes().find(coop::kHostPlayerId);
            bool hasHost = hostRemote != coop.Remotes().end() && hostRemote->second.motion.Newest(hostPose);
            auto hostNearTo = [&](TESObjectREFR* a) {
                coop::Pose at;
                return hasHost && a && GetPose(a, at) && at.space == hostPose.space &&
                    std::hypot(hostPose.x - at.x, hostPose.y - at.y) < kHostNearForOwnSpawns;
            };
            bool listFull = coop.Npcs().size() >= coop::kMaxSharedNpcs;
            for (auto it = m_hiddenUnshared.begin(); it != m_hiddenUnshared.end();)
            {
                TESObjectREFR* a = LookupRef(*it);
                if (a && !HostShares(coop, *it) && hostNearTo(a) && !listFull)
                {
                    ++it;
                    continue;
                }
                if (a)
                {
                    Unstow(a);
                    LOG_INFO("NPCs: %s (%08X) shown again (%s)", Name(a), *it, HostShares(coop, *it) ?
                        "the host's game runs it now" : "the host went away");
                }
                it = m_hiddenUnshared.erase(it);
            }
            NearbyActors(m_nearby);
            std::vector<coop::LocalActor> nearby;
            nearby.reserve(m_nearby.size());
            for (TESObjectREFR* actor : m_nearby)
            {
                coop::LocalActor a;
                a.ref = RefId(actor);
                a.playerOrStandIn = actor == Player() || standIns.IsStandIn(actor);
                uint32_t hostRef = HostRefOf(a.ref);
                a.ourCopy = hostRef && (m_entries.count(hostRef) || net::IsMadeWhilePlaying(a.ref));
                a.sharedByHost = hostRef && (coop.Npcs().count(hostRef) != 0 || SharedRecently(hostRef, now));
                a.enabled = IsEnabled(actor);
                a.alive = !IsDead(actor);
                a.loaded = Is3DLoaded(actor);
                coop::Pose at;
                a.samePlace = GetPose(actor, at) && at.space == myPose.space;
                nearby.push_back(a);
                if (!a.sharedByHost && a.alive && m_hostDead.count(a.ref) && !AiThreadsRunning())
                {
                    uint8_t& tries = m_reKills[a.ref];
                    if (tries < 3)
                    {
                        ++tries;
                        KillPlain(actor);
                        LOG_INFO("NPCs: %s (%08X) is dead in the host's game but came back to life here; dead again "
                            "(try %u)", Name(actor), a.ref, tries);
                    }
                    continue;
                }
                bool alone = !a.ourCopy && !a.sharedByHost && !a.playerOrStandIn && a.alive && a.enabled && a.loaded &&
                    !IsTeammate(actor) &&
                    !net::IsMadeWhilePlaying(a.ref) && !listFull && !coop.Npcs().empty() && hostNearTo(actor);
                if (!alone)
                {
                    m_aloneSince.erase(a.ref);
                    continue;
                }
                uint32_t since = m_aloneSince.try_emplace(a.ref, now).first->second;
                if (now - since < kAloneHideMs)
                    continue;
                m_aloneSince.erase(a.ref);
                bool parented = TopEnableParent(actor) != nullptr;
                if (parented)
                    Stow(actor);
                else
                {
                    StopFighting(actor);
                    SetEnabled(actor, false);
                }
                m_hiddenUnshared.insert(a.ref);
                LOG_INFO("NPCs: %s (%08X) isn't in the host's game (the host is close by); %s here", Name(actor),
                    a.ref, parented ? "put away (it follows an enable parent)" : "switched off");
            }
            for (auto it = m_aloneSince.begin(); it != m_aloneSince.end();)
            {
                bool still = false;
                for (const coop::LocalActor& a : nearby)
                    still = still || a.ref == it->first;
                it = still ? std::next(it) : m_aloneSince.erase(it);
            }
            coop::Holds::Changes changes = m_holds.Look(nearby, coop.Npcs().size() >= coop::kMaxSharedNpcs);
            for (const coop::Holds::Released& r : changes.release)
                LetGoOfHold(r, HostShares(coop, r.ref) || m_entries.count(HostRefOf(r.ref)));
            for (auto it = m_lastHostSpot.begin(); it != m_lastHostSpot.end();)
                it = now - it->second.at > kHostSpotMs ? m_lastHostSpot.erase(it) : std::next(it);
            for (uint32_t ref : changes.start)
            {
                if (net::IsMadeWhilePlaying(ref) && !HostRefOf(ref))
                {
                    TESObjectREFR* own = LookupRef(ref);
                    coop::Pose at;
                    bool hostNear = false;
                    if (own && GetPose(own, at))
                        if (auto host = coop.Remotes().find(coop::kHostPlayerId); host != coop.Remotes().end())
                        {
                            coop::Pose hp;
                            hostNear = host->second.motion.Newest(hp) && hp.space == at.space &&
                                std::hypot(hp.x - at.x, hp.y - at.y) < kHostNearForOwnSpawns;
                        }
                    if (own && (hostNear || coop.SplitZones()))
                    {
                        SetEnabled(own, false);
                        LOG_INFO("NPCs: %s (%08X), made by our game, isn't in the host's game (%s); switched off",
                            Name(own), ref, hostNear ? "the host is close by" : "the host's game runs our area");
                        continue;
                    }
                }
                TESObjectREFR* actor = LookupRef(ref);
                coop::Pose spot;
                if (!actor || !GetPose(actor, spot))
                    continue;
                if (auto last = m_lastHostSpot.find(ref); last != m_lastHostSpot.end() &&
                    last->second.pose.space == myPose.space && !IsInteriorPlace(myPose.space) &&
                    !IsGridCell(static_cast<int>(std::floor(last->second.pose.x / 4096.0f)),
                        static_cast<int>(std::floor(last->second.pose.y / 4096.0f))))
                {
                    LOG_DEBUG("NPCs: %s (%08X) walked out of our view in the host's game (to %.0f, %.0f): ours goes "
                        "there too, not held", Name(actor), ref, last->second.pose.x, last->second.pose.y);
                    Move(actor, last->second.pose);
                    m_lastHostSpot.erase(last);
                    continue;
                }
                spot.flags = 0;
                spot.moves = 0;
                Held& h = m_heldActors[ref];
                h.spot = spot;
                char who[96];
                snprintf(who, sizeof(who), "%s (%08X, held)", Name(actor), ref);
                h.puppet.Start(who, kPuppetStatsEveryMs);
                m_holds.NoteGhost(ref, IsGhost(actor));
                ++m_holdsStarted;
                LOG_INFO("NPCs: %s (%08X) is near us but the host's game doesn't share it (not running it there); "
                    "held still", Name(actor), ref);
            }
            AskWhereHeldAre(coop, now, myPose);
            // died here where the host's game doesn't run the place: it dies there too (quest scripts check)
            for (auto& [ref, h] : m_heldActors)
                if (TESObjectREFR* actor = LookupRef(ref); actor && IsActor(actor) && IsDead(actor) && (ref >> 24) != 0xFF &&
                    m_heldDeaths.size() < 64)
                    m_heldDeaths.push_back(ref);
            for (uint32_t ref : std::exchange(m_heldDeaths, {}))
                if (!coop.HostRunsMyPlace() && m_deathsSent.insert(ref).second)
                {
                    coop.ReportHit(ref, 0, true);
                    LOG_INFO("NPCs: %08X died here, where the host's game doesn't run the place; told the host", ref);
                }
        }
        for (auto& [ref, h] : m_heldActors)
        {
            TESObjectREFR* actor = LookupRef(ref);
            coop::Pose at;
            if (HostShares(coop, ref) || m_entries.count(HostRefOf(ref)))
                continue;
            if (!actor || !IsActor(actor) || !GetPose(actor, at))
                continue;
            if (h.away)
            {
                if (at.space != h.spot.space || IsInteriorPlace(at.space) ||
                    !IsGridCell(static_cast<int>(std::floor(at.x / 4096.0f)), static_cast<int>(std::floor(at.y / 4096.0f))))
                    continue;
                h.away = false;
                at.flags = 0;
                at.moves = 0;
                h.spot = at;
                LOG_DEBUG("NPCs: %s (%08X), held, came back into our view; held where it is", Name(actor), ref);
            }
        }
    }

    void Npcs::LetGoOfHold(const coop::Holds::Released& held, bool nowOurCopy)
    {
        uint32_t ref = held.ref;
        auto it = m_heldActors.find(ref);
        if (it == m_heldActors.end())
            return;
        TESObjectREFR* actor = LookupRef(ref);
        if (actor && !IsActor(actor))
            actor = nullptr;
        if (actor && it->second.restrainedByUs)
            SetRestrained(actor, false);
        if (nowOurCopy)
            LOG_INFO("NPCs: %08X, held, is shared by the host now", ref);
        else if (actor)
        {
            LOG_DEBUG("NPCs: %08X, held, is let go (gone from near us)", ref);
        }
        if (actor && !nowOurCopy && IsDead(actor) && (ref >> 24) != 0xFF && m_heldDeaths.size() < 64)
            m_heldDeaths.push_back(ref);
        m_heldActors.erase(it);
    }

    void Npcs::ReleaseHolds()
    {
        for (const coop::Holds::Released& held : m_holds.ReleaseAll())
            LetGoOfHold(held, false);
        m_heldActors.clear();
    }

    void Npcs::UpdateCopies(coop::Coop& coop, uint32_t now, const coop::Pose& myPose, const StandIns& standIns)
    {
        // no copies right after a load or a frame gap: placing an actor while models are queued can crash
        // TextureLoader::QueueTextureLoad
        if ((m_lastMakeLook && now - m_lastMakeLook > 1000) || InLoadingScreen())
            m_nextMakeAt = now + 4000;
        m_lastMakeLook = now;
        if (coop::IsDue(now, m_nextLimbHeal))
        {
            m_nextLimbHeal = now + 3000;
            for (const auto& [ref, entry] : m_entries)
                if (TESObjectREFR* copy = Find(ref); copy && IsActor(copy) && !IsDead(copy) &&
                    Is3DLoaded(copy) && HealLimbs(copy))
                {
                    if (++m_limbsHealed <= 20)
                        LOG_INFO("NPCs: our copy of %s (%08X) had a crippled limb here (not in the host's game); healed",
                            Name(copy), ref);
                }
        }
        const auto& shared = coop.Npcs();
        TakeBackWhenClosed();
        for (const auto& [ref, npc] : shared)
            m_lastShared[ref] = now;
        for (auto it = m_lastShared.begin(); it != m_lastShared.end();)
            it = now - it->second > 60000 ? m_lastShared.erase(it) : std::next(it);
        auto recently = [&](uint32_t ref) { return SharedRecently(ref, now); };

        for (auto it = m_made.begin(); it != m_made.end();)
        {
            uint32_t ref = it->first;
            ++it;
            TESObjectREFR* copy = Find(ref);
            bool body = copy && IsActor(copy) && IsDead(copy) && Is3DLoaded(copy);
            if (!shared.count(ref) && !recently(ref) && !InventoryBusy(copy) && !body &&
                !CutRecently(copy, 3000))
                Unmake(ref);
        }
        for (auto it = m_rerolled.begin(); it != m_rerolled.end();)
        {
            if (shared.count(*it) || m_made.count(*it) || recently(*it))
            {
                ++it;
                continue;
            }
            if (TESObjectREFR* own = LookupRef(*it))
                Unstow(own);
            it = m_rerolled.erase(it);
        }
        auto stillHere = [&](uint32_t ref) {
            TESObjectREFR* a = Find(ref);
            coop::Pose at;
            return a && IsActor(a) && Is3DLoaded(a) && GetPose(a, at) && at.space == myPose.space;
        };
        for (auto it = m_entries.begin(); it != m_entries.end();)
        {
            uint32_t ref = it->first;
            ++it;
            if (!shared.count(ref) && !recently(ref))
            {
                Release(ref);
                m_nextHoldLook = 0;
            }
        }
        for (auto it = m_killed.begin(); it != m_killed.end();)
            it = shared.count(it->first) ? std::next(it) : m_killed.erase(it);
        for (auto it = m_nextRevive.begin(); it != m_nextRevive.end();)
            it = shared.count(it->first) ? std::next(it) : m_nextRevive.erase(it);
        for (auto it = m_switchedOff.begin(); it != m_switchedOff.end();)
            it = shared.count(it->first) ? std::next(it) : m_switchedOff.erase(it);

        const float showDistance = ShowDistance();
        int makesLeft = kMakesPerFrame;
        for (auto& [ref, npc] : shared)
        {
            coop::Pose pose;
            float reach = m_entries.count(ref) || m_made.count(ref) ? showDistance + kShowMargin : showDistance;
            bool sampled = npc.motion.Sample(now, pose);
            if (coop::Pose newestSpot; npc.motion.Newest(newestSpot))
                m_lastHostSpot[ref] = {newestSpot, now};
            bool here = sampled && pose.space == myPose.space &&
                std::hypot(pose.x - myPose.x, pose.y - myPose.y) <= reach;
            bool made = OursIsMade(ref);
            if (!here && !made && !npc.dead && !net::IsMadeWhilePlaying(ref) && coop::IsDue(now, m_nextAway[ref]))
            {
                coop::Pose hostAt, at;
                TESObjectREFR* ours = LookupRef(ref);
                if (npc.motion.Newest(hostAt) && hostAt.space != myPose.space && ours && IsActor(ours) &&
                    ours != Player() && !standIns.IsStandIn(ours) && !IsDead(ours) && IsEnabled(ours) &&
                    !IsTeammate(ours) && GetPose(ours, at) && at.space == myPose.space)
                {
                    m_nextAway[ref] = now + kAwayEveryMs;
                    Release(ref);
                    if (MoveIntoPlace(ours, hostAt))
                        LOG_INFO("NPCs: %s (%08X) is in another place in the host's game (%08X); ours went there too",
                            Name(ours), ref, hostAt.space);
                    else
                        LOG_WARN("NPCs: %s (%08X) is in another place in the host's game (%08X); ours couldn't be moved "
                            "there", Name(ours), ref, hostAt.space);
                }
            }
            TESObjectREFR* actor = here ? Find(ref) : nullptr;
            if (actor && (!IsActor(actor) || actor == Player() || standIns.IsStandIn(actor)))
                actor = nullptr;
            bool keepOwn = actor && IsPersistentRef(actor);
            if (keepOwn && !made && coop::CompareRolls(npc.rolled, RolledAs(actor)) == coop::RollMatch::Different &&
                m_keptOwnRoll.insert(ref).second)
            {
                uint32_t was = RolledAs(actor);
                bool rerolled = !InCombat(actor) && RerollTo(actor, npc.rolled);
                LOG_INFO("NPCs: %s (%08X) rolled %08X here but %08X in the host's game; it's persistent (its dialogue and "
                    "scripts use it), so %s", Name(actor), ref, was, npc.rolled,
                    rerolled ? "ours took the host's pick in place" : "ours is kept");
                if (rerolled)
                    continue;
            }
            bool rollSettling = false;
            if (actor && !made && !keepOwn)
            {
                if (InCombat(actor))
                    m_lastFight[ref] = now;
                auto fought = m_lastFight.find(ref);
                rollSettling = fought != m_lastFight.end() && now - fought->second < 5000;
            }
            if (actor && !made && !keepOwn && !rollSettling &&
                coop::CompareRolls(npc.rolled, RolledAs(actor)) == coop::RollMatch::Different)
            {
                LOG_INFO("NPCs: %s (%08X) is %08X here but %08X in the host's game (each game rolls its own); "
                    "switched ours off, making a copy of the host's", Name(actor), ref, RolledAs(actor), npc.rolled);
                Release(ref);
                Stow(actor);
                m_rerolled.insert(ref);
                m_killed.erase(ref);
                m_nextRevive.erase(ref);
                m_switchedOff.erase(ref);
                m_localDeaths.erase(ref);
                m_piled.erase(ref);
                made = true;
                actor = nullptr;
            }
            if (made && !here)
            {
                if (m_made.count(ref))
                    Unmake(ref);
                continue;
            }
            if (made && !actor && makesLeft > 0)
            {
                actor = Make(ref, npc, pose, now);
                --makesLeft;
            }
            auto it = m_entries.find(ref);
            if (!actor)
            {
                if (it != m_entries.end() && !stillHere(ref))
                    Release(ref);
                else if (it != m_entries.end() && sampled && pose.space == myPose.space && !made)
                {
                    coop::Pose newest = pose;
                    npc.motion.Newest(newest);
                    if (TESObjectREFR* ours = Find(ref); ours && IsActor(ours) && newest.space == myPose.space)
                    {
                        LOG_DEBUG("NPCs: %s (%08X) went out of our view in the host's game (to %.0f, %.0f): ours too",
                            Name(ours), ref, newest.x, newest.y);
                        Release(ref);
                        Move(ours, newest);
                    }
                }
                continue;
            }

            if (!IsEnabled(actor))
            {
                SwitchedOff& off = m_switchedOff[ref];
                if (!off.since)
                    off.since = now;
                else if (now - off.since >= kSwitchOnAfterMs && now - npc.heardAt <= kSwitchOnHeardMs &&
                    off.tries < kMaxSwitchOns && coop::IsDue(now, off.nextTry))
                {
                    off.nextTry = now + kSwitchOnEveryMs;
                    ++off.tries;
                    SetEnabled(actor, true);
                    LOG_INFO("NPCs: %s (%08X) was switched off here, not in the host's game; switched it on%s",
                        Name(actor), ref, off.tries == kMaxSwitchOns ? " (the last try: something keeps switching it "
                        "off here)" : "");
                }
                continue;
            }
            if (auto off = m_switchedOff.find(ref); off != m_switchedOff.end())
                off->second.since = 0;

            if (IsDead(actor))
            {
                uint32_t& diedAt = m_localDeaths[ref];
                if (!diedAt)
                    diedAt = now;
                if (!m_piled.count(ref) && now - diedAt < 4000)
                    if (uint8_t kind = PileKind(actor))
                    {
                        m_piled.insert(ref);
                        if (npc.pile != kind)
                            coop.ReportPile(ref, kind);
                        LOG_DEBUG("NPCs: our copy of %08X turned to %s here", ref, kind == net::kPileGoo ? "goo" : "ash");
                    }
            }
            else if (m_localDeaths.erase(ref))
                m_piled.erase(ref);

            if (npc.dead)
            {
                coop::CopyKill& kill = m_killed[ref];
                int lifeBefore = LifeState(actor);
                bool aiRunning = AiThreadsRunning();
                static bool s_saidFlag = false;
                if (!s_saidFlag)
                {
                    s_saidFlag = true;
                    LOG_INFO("Frame: the AI threads' flag read %d in our frame code (thread %lu)", aiRunning,
                        GetCurrentThreadId());
                }
                bool pocketsOpen = !IsDead(actor) && InventoryBusy(actor);
                if (pocketsOpen)
                    CloseScreenForChange("They were killed in the host's game");
                switch (aiRunning || pocketsOpen ? coop::CopyKill::Do::Nothing : kill.Step(now, IsDead(actor)))
                {
                case coop::CopyKill::Do::Unprotect:
                    Unprotect(actor);
                    if (kill.Tries() > 1)
                        LOG_INFO("NPCs: our copy of %s (%08X) didn't stay dead (life state %d); killing it again (try %d "
                            "of %d)", Name(actor), ref, lifeBefore, kill.Tries(), coop::CopyKill::kMaxTries);
                    break;
                case coop::CopyKill::Do::Kill:
                    m_hostDead.insert(ref);
                    KillPlain(actor);
                    ++m_kills;
                    LOG_DEBUG("NPCs: %s (%08X) died on the host; killed our copy (life state %d -> %d; limbs gone there "
                        "%04X, not cut here)", Name(actor), ref, lifeBefore, LifeState(actor), npc.limbs);
                    break;
                case coop::CopyKill::Do::GiveUp:
                    LOG_WARN("NPCs: our copy of %s (%08X) doesn't stay dead here (life state %d after %d kills); left "
                        "alone", Name(actor), ref, lifeBefore, coop::CopyKill::kMaxTries);
                    break;
                default:
                    if (aiRunning && !m_saidAiRunning)
                    {
                        m_saidAiRunning = true;
                        LOG_WARN("NPCs: the game's AI threads were running when we came to kill %08X; waiting", ref);
                    }
                    break;
                }
                if (it != m_entries.end())
                    Release(ref);
                m_bodies.MatchLimbs(coop, actor, ref, npc, now);
                if (npc.pile && IsDead(actor) && !m_piled.count(ref))
                {
                    MakePile(actor, npc.pile);
                    m_piled.insert(ref);
                    LOG_DEBUG("NPCs: %s (%08X) turned to %s on the host: ours too", Name(actor), ref,
                        npc.pile == net::kPileGoo ? "goo" : "ash");
                }
                continue;
            }
            m_killed.erase(ref);
            m_hostDead.erase(ref);
            m_reKills.erase(ref);
            if (!IsDead(actor) && !IsKnockedOut(actor))
            {
                m_nextRevive.erase(ref);
                m_reviveTries.erase(ref);
            }
            if (IsDead(actor))
            {
                auto due = m_nextRevive.find(ref);
                if (due == m_nextRevive.end())
                    m_nextRevive[ref] = now + kReviveAfterMs;
                else if (coop::IsDue(now, due->second) && !InventoryBusy(actor) && m_made.count(ref) &&
                    !CutRecently(actor, 3000))
                {
                    LOG_INFO("NPCs: our copy of %s (%08X) is dead but the host's is alive; making a new copy", Name(actor),
                        ref);
                    m_nextRevive.erase(ref);
                    Unmake(ref);
                }
                else if (coop::IsDue(now, due->second) && !InventoryBusy(actor) && !IsPersistentRef(actor) &&
                    m_reviveTries[ref] >= 3)
                {
                    LOG_INFO("NPCs: %s (%08X) stays dead here after %u tries (alive on the host); switched ours off, "
                        "making a copy of the host's", Name(actor), ref, m_reviveTries[ref]);
                    m_reviveTries.erase(ref);
                    Release(ref);
                    Stow(actor);
                    m_rerolled.insert(ref);
                    m_killed.erase(ref);
                    m_nextRevive.erase(ref);
                    m_switchedOff.erase(ref);
                    m_localDeaths.erase(ref);
                    m_piled.erase(ref);
                }
                else if (coop::IsDue(now, due->second) && !InventoryBusy(actor) && !AiThreadsRunning())
                {
                    ++m_reviveTries[ref];
                    LOG_INFO("NPCs: %s (%08X) is dead here but alive on the host (health %.0f / %.0f there); bringing "
                        "it back", Name(actor), ref, npc.health, npc.maxHealth);
                    m_nextRevive[ref] = now + kReviveEveryMs;
                    ++m_deadHere;
                    Resurrect(actor);
                    if (it != m_entries.end())
                        it->second.hostHealth = -1;
                }
                continue;
            }
            if (npc.down)
                continue;
            // knocked over on the host with no push heard (an explosion): fall too once the host's flag has been on a moment
            if (npc.knocked)
                m_hostFellAt.emplace(ref, now);
            else
                m_hostFellAt.erase(ref);
            auto fell = m_hostFellAt.find(ref);
            bool hostFell = fell != m_hostFellAt.end() && fell->second && now - fell->second >= kPushWaitMs;
            if (hostFell)
                fell->second = 0;
            if (npc.knocked || KnockedState(actor) != 0)
            {
                if (hostFell && KnockedState(actor) == 0 && !m_knockedHere.count(ref) && !m_tippedHere.count(ref))
                {
                    KnockOver(actor);
                    m_knockedHere.insert(ref);
                    LOG_DEBUG("NPCs: %s (%08X) was knocked over on the host: ours too", Name(actor), ref);
                }
                else if (!npc.knocked && !m_knockedHere.count(ref) && m_tippedHere.insert(ref).second)
                {
                    // tipped over here first: the host's falls too
                    coop.SendWorldCommand(net::WorldCommand{net::WorldCommandKind::KnockOver, ref, net::kPlayerTarget});
                    LOG_DEBUG("NPCs: %s (%08X) was knocked over here: asked the host's to fall too", Name(actor), ref);
                }
                // down or getting up it moves by its own physics and animation: let go
                if (it != m_entries.end() && !it->second.puppetPaused)
                {
                    it->second.puppet.Release(actor);
                    it->second.puppetPaused = true;
                }
                continue;
            }
            m_knockedHere.erase(ref);
            m_tippedHere.erase(ref);
            if (IsKnockedOut(actor))
            {
                auto due = m_nextRevive.find(ref);
                if (due == m_nextRevive.end())
                    m_nextRevive[ref] = now + kReviveAfterMs;
                else if (coop::IsDue(now, due->second))
                {
                    LOG_INFO("NPCs: %s (%08X) is knocked out here but up on the host; waking it", Name(actor), ref);
                    m_nextRevive[ref] = now + kReviveEveryMs;
                    ++m_deadHere;
                    WakeUp(actor);
                    if (it != m_entries.end())
                        it->second.hostHealth = -1;
                }
                continue;
            }

            if (it == m_entries.end())
            {
                if (m_entries.size() >= coop::kMaxSharedNpcs)
                {
                    if (!m_warnedFull)
                        LOG_WARN("NPCs: copying %zu already; the rest are left to their own AI",
                            coop::kMaxSharedNpcs);
                    m_warnedFull = true;
                    continue;
                }
                it = m_entries.emplace(ref, Entry{}).first;
                char who[96];
                snprintf(who, sizeof(who), "%s (%08X)", Name(actor), ref);
                it->second.puppet.Start(who, kPuppetStatsEveryMs);
                SetCopyBodyTurns(actor, true);
                if (s_labSteps & 8)
                    SetCombatOff(actor, true);
                LOG_DEBUG("NPCs: copying %s", who);
            }
            Entry& e = it->second;
            if (coop::IsDue(now, e.nextCalmCheck))
            {
                e.nextCalmCheck = now + 1000;
                if (!IsDead(actor) && CombatTarget(actor))
                {
                    StopFighting(actor);
                    SetCombatOff(actor, true);
                    if (e.calmed++ < 3)
                        LOG_INFO("NPCs: our copy of %s (%08X) started a fight by itself; calmed (the host decides fights)",
                            Name(actor), ref);
                }
            }

            coop::Pose current;
            if (!GetPose(actor, current) || current.space != pose.space ||
                std::hypot(current.x - pose.x, current.y - pose.y) > coop::kTeleportDistance)
            {
                if (coop::IsDue(now, e.nextBringAt))
                {
                    e.nextBringAt = now + kBringEveryMs;
                    BringToPlayer(actor);
                    Move(actor, pose);
                    ++m_brought;
                }
                continue;
            }
            if (!Is3DLoaded(actor))
                continue;
            // seats and beds: the copy sits and gets up with the host's NPC, in the same seat and spot, through the game's
            // own moves
            net::NpcSeat host = coop.NpcSeatOf(ref);
            SeatState mine = ReadSeat(actor);
            bool hostDown = host.phase == net::NpcSeat::kSittingDown || host.phase == net::NpcSeat::kSeated;
            bool sameSeat = hostDown && mine.seat == host.seat && mine.index == host.index;
            SetCopySeat(actor, hostDown ? host.seat : 0, sameSeat);
            // after its own exit, take over a moment later, past the exit's last poses
            if (e.lastSeatPhase == net::NpcSeat::kGettingUp && !mine.phase)
                e.upAt = now;
            e.lastSeatPhase = mine.phase;
            if (host.phase != net::NpcSeat::kNone)
                e.hostSeatPhase = host.phase;   // how the host's NPC was last in its seat
            else if (mine.phase != net::NpcSeat::kSeated)
                e.hostSeatPhase = net::NpcSeat::kNone;
            // sit down from the same spot a stream delay later (the game picks the entry by where the actor stands)
            if (!hostDown || mine.phase == net::NpcSeat::kSeated)
                e.sitDue = 0, e.sitStartedAt = 0, e.sitStraightIn = false;
            else if (!mine.phase && !e.sitDue && !e.sitStartedAt)
                e.sitDue = now + (host.phase == net::NpcSeat::kSittingDown ? npc.motion.DelayMs() : 0) + 1;
            if (hostDown && !mine.phase && !InMenu() && coop::IsDue(now, e.nextSitTry))
            {
                if (e.sitStartedAt && now - e.sitStartedAt > kSitStartsMs)
                {
                    LOG_DEBUG("NPCs: %08X didn't start sitting down (animation action %d)", ref, AnimAction(actor));
                    e.sitStartedAt = 0;
                    e.sitStraightIn = true;
                    e.sitDue = now;
                }
                else if (!e.sitStartedAt && e.sitDue && coop::IsDue(now, e.sitDue))
                {
                    // the host's NPC was seated before we came: seat ours straight in
                    e.nextSitTry = now + kSeatRetryMs;
                    bool instant = e.sitStraightIn;
                    if (!instant)
                        ResetAnimation(actor, 3);   // the host's NPC finished its idle before sitting: so does ours
                    const char* why = "";
                    e.sitDue = 0;
                    if (SitLikeHost(actor, LookupRef(host.seat), host.index, instant, &why))
                    {
                        e.sitStartedAt = instant ? 0 : now;
                        LOG_DEBUG("NPCs: %08X %s seat %08X (spot %u), as the host's NPC", ref,
                            instant ? "put straight into" : "sits down in", host.seat, host.index);
                    }
                    else
                        LOG_DEBUG("NPCs: %08X can't sit as the host's NPC (seat %08X, spot %u): %s", ref, host.seat,
                            host.index, why);
                }
            }
            if (hostDown && (e.sitStartedAt || mine.phase == net::NpcSeat::kSittingDown))
                StepSit(actor);
            // seated, only the seat's animation moves it
            coop::Pose seated;
            if (mine.phase != net::NpcSeat::kSeated || !GetPose(actor, seated))
                e.seatHeld = false, e.seatedAt = 0;
            else if (!e.seatedAt)
                e.seatedAt = now;
            else if (!e.seatHeld && now - e.seatedAt >= kSettledMs)   // past the entry's last turn
                e.seatPose = seated, e.seatHeld = true;
            else if (e.seatHeld && std::hypot(seated.x - e.seatPose.x, seated.y - e.seatPose.y) > 1.0f)
            {
                SetMovementFlags(actor, 0);
                coop::Pose back = e.seatPose;
                back.heading = seated.heading;   // where it sits, not how it faces
                Move(actor, back);
                ++m_seatPutBacks;
            }
            if (coop::IsDue(now, e.nextSitCheck))
            {
                e.nextSitCheck = now + kSitCheckEveryMs;
                // seated straight in it may lack the seat's loop: get up and sit down again
                if (sameSeat && mine.phase == net::NpcSeat::kSeated && FurnitureAnim(actor).empty())
                {
                    if (!e.loopMissingSince)
                        e.loopMissingSince = now;
                    else if (now - e.loopMissingSince >= kSeatLoopMs && !e.sitStraightIn)
                    {
                        LOG_DEBUG("NPCs: %08X sits without its seat's loop; sits down again", ref);
                        e.loopMissingSince = 0;
                        GetOutOfSeatNow(actor);
                        e.sitDue = now + 1;
                        e.nextSitTry = now;
                    }
                }
                else
                    e.loopMissingSince = 0;
                if (mine.phase == net::NpcSeat::kSeated && !sameSeat && coop::IsDue(now, e.nextGetUp))
                {
                    // a get-up that didn't take, or the host's NPC sprang up (alarmed): out at once
                    bool sprang = !hostDown && e.hostSeatPhase == net::NpcSeat::kSeated;
                    e.nextGetUp = now + kSeatRetryMs;
                    if (e.getUpTried || sprang)
                        GetOutOfSeatNow(actor);
                    else
                        GetUpLikeHost(actor);
                    ++m_stoodUp;
                    LOG_DEBUG("NPCs: %08X gets up%s, as the host's NPC %s", ref, e.getUpTried || sprang ? " at once" : "",
                        hostDown ? "sits elsewhere" : "did");
                    e.getUpTried = true;
                }
                if (mine.phase != net::NpcSeat::kSeated)
                    e.getUpTried = false;
                // an entry or exit that never finished while the host's NPC is up: out at once
                if (!mine.phase || mine.phase == net::NpcSeat::kSeated || sameSeat)
                    e.seatStuckSince = 0;
                else if (!e.seatStuckSince)
                    e.seatStuckSince = now;
                else if (now - e.seatStuckSince >= kSeatStuckMs)
                {
                    LOG_DEBUG("NPCs: %08X stuck %s; out of the seat at once", ref,
                        mine.phase == net::NpcSeat::kGettingUp ? "getting up" : "sitting down");
                    e.seatStuckSince = 0;
                    ReleaseSeat(actor);
                    ResetAnimation(actor, 3);
                    Move(actor, pose);
                }
            }
            // ours move it only out of seats, and not right after its exit
            if (!mine.phase && !e.sitStartedAt && static_cast<int32_t>(now - e.upAt) >= static_cast<int32_t>(kAfterExitMs))
            {
                if (e.puppetPaused)
                    e.puppet.EaseTurns(now + kEaseTurnsMs, now);
                e.puppet.Update(actor, pose, now);
                e.puppetPaused = false;
            }
            else if (!e.puppetPaused)
            {
                // let go of the walk or turn ours held
                e.puppet.Release(actor);
                e.puppetPaused = true;
            }

            bool off = !IsDead(actor) && std::fabs(npc.health - Health(actor)) >= 1.0f;
            if (!off)
                e.driftSince = 0;
            else if (!e.driftSince)
                e.driftSince = now;
            bool drifted = off && now - e.driftSince >= 1000 && coop::IsDue(now, e.nextHealthFix);
            if (drifted)
            {
                e.nextHealthFix = now + 500;
                LOG_DEBUG("NPCs: %08X has %.0f health here, %.0f in the host's game: matched", ref, Health(actor),
                    npc.health);
            }
            if (npc.health != e.hostHealth || drifted)
            {
                float max = MaxHealth(actor);
                if (std::fabs(max - npc.maxHealth) > 0.5f)
                {
                    if (e.ownMaxHealth == 0)
                        e.ownMaxHealth = max;
                    SetMaxHealth(actor, npc.maxHealth);
                }
                float change = npc.health - Health(actor);
                if (std::fabs(change) >= 0.5f)
                {
                    ChangeHealth(actor, change);
                    ++m_healthSets;
                }
                e.hostHealth = npc.health;
            }
            bool settled = true;
            if (made)
            {
                auto m = m_made.find(ref);
                if (m != m_made.end())
                {
                    if (!m->second.loadedAt)
                        m->second.loadedAt = now;
                    settled = now - m->second.loadedAt >= kSettleMs;
                }
            }
            bool pockets = InventoryBusy(actor);
            if (settled && !pockets && npc.gearChanges && coop::IsDue(now, e.nextGearCheck))
            {
                e.nextGearCheck = now + kGearEveryMs;
                if (e.gearChanges != npc.gearChanges)
                {
                    e.gearChanges = npc.gearChanges;
                    e.dressings = 0;
                }
                std::vector<net::WornItem> worn = WornGear(actor);
                if (worn != npc.gear && e.dressings < kMaxDressings)
                {
                    ++e.dressings;
                    size_t takenOut = 0, putOn = 0;
                    if (s_labSteps & 2)
                        for (const net::WornItem& h : npc.gear)
                            if (std::find(worn.begin(), worn.end(), h) == worn.end() && Wear(actor, h))
                                ++putOn;
                    if (s_labSteps & 1)
                        for (const net::WornItem& w : worn)
                            if (std::none_of(npc.gear.begin(), npc.gear.end(),
                                [&](const net::WornItem& h) { return h.item == w.item; }))
                            {
                                RemoveItem(actor, w.item);
                                ++takenOut;
                            }
                    ++m_dressed;
                    LOG_DEBUG("NPCs: dressed our copy of %08X like the host's (%zu items; put on %zu, took out %zu)",
                        ref, npc.gear.size(), putOn, takenOut);
                }
                else if (worn != npc.gear && e.dressings == kMaxDressings)
                {
                    ++e.dressings;
                    LOG_INFO("NPCs: our copy of %08X still wears something else than the host's after %u tries", ref,
                        kMaxDressings);
                }
            }
            if (npc.weapon != e.weapon)
                e.weaponGifts = 0;
            if (settled && !pockets && (npc.weapon != e.weapon || coop::IsDue(now, e.nextWeaponCheck)))
            {
                e.weapon = npc.weapon;
                e.nextWeaponCheck = now + kWeaponCheckEveryMs;
                if (npc.weapon && e.weaponGifts < kMaxWeaponGifts && e.allGifts < kMaxGiftsPerCopy &&
                    (s_labSteps & 4) && !(HeldWeaponId(actor) == npc.weapon && HoldsHarmless(actor)) &&
                    AddAndEquip(actor, npc.weapon, &e.rounds))
                {
                    ++e.weaponGifts;
                    if (++e.allGifts == kMaxGiftsPerCopy)
                        LOG_WARN("NPCs: gave %08X %u weapons; no more (the host keeps changing them?)", ref,
                            kMaxGiftsPerCopy);
                    if (e.gaveWeapon && e.gaveWeapon != npc.weapon)
                        RemoveItem(actor, e.gaveWeapon);
                    e.gaveWeapon = npc.weapon;
                    ++m_weapons;
                    LOG_DEBUG("NPCs: %08X now holds %08X", ref, npc.weapon);
                }
            }
            if (e.idle && std::hypot(pose.x - myPose.x, pose.y - myPose.y) > kIdleNearUs * 1.5f)
                e.idle = 0;
            if (npc.idle != e.idle)
            {
                // near copies only: a far copy's cell unloading mid-load crashes in Animation_SpecialIdleFree
                if (!npc.idle)
                {
                    // the host's ended: ours too, whichever part of it plays; in a seat only that idle (getting up is one too)
                    uint32_t playing = PlayingIdle(actor);
                    if (e.idle && playing && (playing == e.idle || (!mine.phase && !hostDown)))
                        ResetAnimation(actor, 3);
                    e.idle = 0;
                }
                // both seated or both up
                else if (!(pose.flags & coop::Pose::kWeaponOut) &&
                    (mine.phase == net::NpcSeat::kSeated ? host.phase == net::NpcSeat::kSeated : !mine.phase && !hostDown) &&
                    std::hypot(pose.x - myPose.x, pose.y - myPose.y) < kIdleNearUs && PlayIdle(actor, npc.idle))
                {
                    e.idle = npc.idle;
                    ++m_idles;
                    LOG_DEBUG("NPCs: %08X plays idle %08X", ref, npc.idle);
                }
            }
        }
    }

    void Npcs::Attack(uint32_t ref, uint8_t shots, bool reload, bool release)
    {
        TESObjectREFR* actor = m_entries.count(ref) ? Find(ref) : nullptr;
        if (OursIsMade(ref))
        {
            auto m = m_made.find(ref);
            if (m == m_made.end() || !m->second.loadedAt || GetTickCount() - m->second.loadedAt < kSettleMs)
                actor = nullptr;
        }
        if (!actor || !IsActor(actor) || IsDead(actor) || !Is3DLoaded(actor) || InLoadingScreen())
        {
            ++m_attacksNotShown;
            return;
        }
        if (!(StanceFlags(actor) & coop::Pose::kWeaponOut))
        {
            ++m_attacksNotShown;
            if (InScriptAnimation(actor))
                StopIdle(actor);
            SetAlert(actor, true);
            SetWeaponOut(actor, true);
            LOG_DEBUG("NPCs: %08X didn't attack (%u shots): its weapon isn't out; drawing it", ref, shots);
            return;
        }
        if (InScriptAnimation(actor))
            StopIdle(actor);
        if (shots)
        {
            PlayNpcAttack(actor, shots);
            ++m_attacksShown;
            LOG_DEBUG("NPCs: %08X attacks (%u shots)", ref, shots);
        }
        if (reload)
        {
            if (Reload(actor, 1))
                ++m_reloadsShown;
            LOG_DEBUG("NPCs: %08X reloads", ref);
        }
        if (release)
        {
            ReleaseNpcThrow(actor);
            LOG_DEBUG("NPCs: %08X's throw left its hand", ref);
        }
    }

    void Npcs::Release(uint32_t ref)
    {
        auto it = m_entries.find(ref);
        if (it == m_entries.end())
            return;
        if (TESObjectREFR* actor = Find(ref); actor && IsActor(actor))
        {
            SetCopyBodyTurns(actor, false);
            SetCopySeat(actor, 0, false);
            it->second.puppet.Release(actor);
            SetAlert(actor, false);
            SetCombatOff(actor, false);
            if (it->second.ownMaxHealth > 0)
                SetMaxHealth(actor, it->second.ownMaxHealth);
            TakeBack gifts{RefId(actor), it->second.gaveWeapon, std::move(it->second.rounds)};
            if (gifts.weapon || !gifts.rounds.Empty())
            {
                if (!InventoryBusy(actor))
                    TakeBackGifts(actor, gifts);
                else if (m_takeBacks.size() < kMaxTakeBacks)
                {
                    m_takeBacks.push_back(std::move(gifts));
                    LOG_DEBUG("NPCs: %08X's body is open on our screen: what we gave it is taken back once it closes",
                        ref);
                }
            }
        }
        LOG_DEBUG("NPCs: %08X is back to its own AI", ref);
        m_entries.erase(it);
    }

    bool Npcs::OursIsMade(uint32_t ref) const { return net::IsMadeWhilePlaying(ref) || m_rerolled.count(ref); }

    TESObjectREFR* Npcs::Find(uint32_t ref) const
    {
        if (!OursIsMade(ref))
            return LookupRef(ref);
        auto it = m_made.find(ref);
        return it == m_made.end() ? nullptr : LookupRef(it->second.localId);
    }

    TESObjectREFR* Npcs::Make(uint32_t ref, const coop::RemoteNpc& npc, const coop::Pose& pose, uint32_t now)
    {
        if (m_made.count(ref))
        {
            LOG_INFO("NPCs: our copy of %08X is gone; making another", ref);
            if (TESObjectREFR* old = LookupRef(m_made[ref].localId); old && IsActor(old))
            {
                Park(old, m_made[ref].from);
            }
            m_made.erase(ref);
            m_entries.erase(ref);
        }
        if (m_made.size() >= coop::kMaxNpcs || !coop::IsDue(now, m_nextMakeAt))
            return nullptr;
        m_nextMakeAt = now + kMakeEveryMs;
        uint32_t from = coop::MakeCopyFrom(npc.base, npc.rolled);
        TESObjectREFR* actor = TakeParked(from);
        bool reused = actor != nullptr;
        if (!actor)
        {
            actor = PlaceActor(from);
            SetPersistent(actor, true);
        }
        if (!actor)
        {
            LOG_WARN("NPCs: couldn't make a copy of the host's %08X from %08X (not an NPC or creature here: mods "
                "differ?)", ref, from);
            m_nextMakeAt = now + 5000;
            return nullptr;
        }
        Move(actor, pose);
        Made m;
        m.localId = RefId(actor);
        m.from = from;
        m_made[ref] = m;
        ++m_madeCount;
        LOG_DEBUG("NPCs: %s %08X %s, our copy of the host's %08X (from %08X)", reused ? "reused parked" : "made",
            RefId(actor), Name(actor), ref, from);
        return actor;
    }

    void Npcs::TakeBackGifts(TESObjectREFR* actor, TakeBack& gifts)
    {
        if (gifts.weapon)
        {
            RemoveItem(actor, gifts.weapon);
            if (IsDead(actor))
                LOG_DEBUG("NPCs: %08X's body: its own weapon is left to the fill from the host's body", RefId(actor));
        }
        int32_t rounds = 0;
        for (const auto& [ammo, count] : gifts.rounds.TakeBack(
                 [&](uint32_t id) { TESForm* f = LookupForm(id); return f ? ItemCount(actor, f) : 0; }))
        {
            ChangeItem(actor, ammo, -count);
            rounds += count;
        }
        if (rounds)
            LOG_DEBUG("NPCs: took back the %d rounds we gave %08X", rounds, RefId(actor));
    }

    void Npcs::TakeBackWhenClosed()
    {
        if (m_takeBacks.empty())
            return;
        for (auto it = m_takeBacks.begin(); it != m_takeBacks.end();)
        {
            TESObjectREFR* actor = LookupRef(it->ourRef);
            if (InventoryBusy(actor))
            {
                ++it;
                continue;
            }
            if (actor && IsActor(actor))
                TakeBackGifts(actor, *it);
            it = m_takeBacks.erase(it);
        }
    }

    void Npcs::Unmake(uint32_t ref)
    {
        TESObjectREFR* actor = Find(ref);
        auto made = m_made.find(ref);
        uint32_t from = made != m_made.end() ? made->second.from : 0;
        Release(ref);
        if (actor)
            Park(actor, from);
        m_made.erase(ref);
        m_killed.erase(ref);
        m_nextRevive.erase(ref);
        m_localDeaths.erase(ref);
        m_piled.erase(ref);
        ++m_unmadeCount;
        LOG_DEBUG("NPCs: parked our copy of %08X", ref);
    }

    TESObjectREFR* Npcs::BodyOf(uint32_t hostRef, uint32_t now) const
    {
        if (m_entries.count(hostRef))
            return nullptr;
        TESObjectREFR* actor = Find(hostRef);
        if (!actor || !IsActor(actor) || !IsDead(actor))
            return nullptr;
        if (auto made = m_made.find(hostRef); made != m_made.end() &&
            (!made->second.loadedAt || now - made->second.loadedAt < kSettleMs))
            return nullptr;
        for (const TakeBack& gifts : m_takeBacks)
            if (gifts.ourRef == RefId(actor))
                return nullptr;
        return actor;
    }

    bool Npcs::HostShares(const coop::Coop& coop, uint32_t ourRef) const
    {
        uint32_t hostRef = HostRefOf(ourRef);
        return hostRef && coop.Npcs().count(hostRef) != 0;
    }

    uint32_t Npcs::HostRefOf(uint32_t ourRef) const
    {
        if (!net::IsMadeWhilePlaying(ourRef))
            return ourRef;
        for (auto& [hostRef, m] : m_made)
            if (m.localId == ourRef)
                return hostRef;
        return 0;
    }

    std::vector<uint32_t> Npcs::MadeRefIds() const
    {
        std::vector<uint32_t> ids;
        for (auto& [_, m] : m_made)
            ids.push_back(m.localId);
        return ids;
    }

    void Npcs::Stow(TESObjectREFR* actor)
    {
        if (!actor)
            return;
        coop::Pose at;
        bool known = GetPose(actor, at);
        StopFighting(actor);
        SetEnabled(actor, false);
        if (known)
        {
            m_stowed[RefId(actor)] = at;
            PlaceAt(actor, at.x, at.y, at.z - 30000.0f);
        }
    }

    void Npcs::Unstow(TESObjectREFR* actor)
    {
        if (!actor)
            return;
        if (auto it = m_stowed.find(RefId(actor)); it != m_stowed.end())
        {
            PlaceAt(actor, it->second.x, it->second.y, it->second.z);
            m_stowed.erase(it);
        }
        SetEnabled(actor, true);
    }

    void Npcs::ShowHiddenUnshared()
    {
        for (uint32_t ref : m_hiddenUnshared)
            if (TESObjectREFR* a = LookupRef(ref))
                Unstow(a);
        m_hiddenUnshared.clear();
        m_aloneSince.clear();
    }

    void Npcs::ReleaseAll()
    {
        ReleaseHolds();
        ShowHiddenUnshared();
        while (!m_made.empty())
            Unmake(m_made.begin()->first);
        while (!m_entries.empty())
            Release(m_entries.begin()->first);
        for (uint32_t ref : m_rerolled)
            if (TESObjectREFR* own = LookupRef(ref))
                Unstow(own);
        m_rerolled.clear();
        m_nextAway.clear();
        m_reviveTries.clear();
        m_hostDead.clear();
        m_reKills.clear();
        m_killed.clear();
        m_nextRevive.clear();
        m_switchedOff.clear();
        m_keptOwnRoll.clear();
        ResetCopyTurns();
    }

    bool Npcs::SharedRecently(uint32_t ref, uint32_t now) const
    {
        auto it = m_lastShared.find(ref);
        return it != m_lastShared.end() && now - it->second < kShareGraceMs;
    }

    void Npcs::Forget()
    {
        m_strayLookAt = GetTickCount() + 3000;
        m_lastFight.clear();
        m_stowed.clear();
        m_hiddenUnshared.clear();
        m_aloneSince.clear();
        m_lastShared.clear();
        m_holds.ReleaseAll();
        m_heldActors.clear();
        m_entries.clear();
        m_made.clear();
        m_rerolled.clear();
        m_nextAway.clear();
        m_reviveTries.clear();
        m_hostDead.clear();
        m_reKills.clear();
        m_killed.clear();
        m_nextRevive.clear();
        m_switchedOff.clear();
        for (auto it = m_localDeaths.begin(); it != m_localDeaths.end();)
            it = net::IsMadeWhilePlaying(it->first) ? m_localDeaths.erase(it) : std::next(it);
        for (auto it = m_piled.begin(); it != m_piled.end();)
            it = net::IsMadeWhilePlaying(*it) ? m_piled.erase(it) : std::next(it);
        m_watched.clear();
        m_bodies.Forget();
        m_talkHeld.clear();
        m_keptOwnRoll.clear();
        ResetCopyTurns();
    }

    void Npcs::LogStats(uint32_t now, size_t shared)
    {
        if (!coop::IsDue(now, m_nextStats))
            return;
        bool first = m_nextStats == 0;
        m_nextStats = now + kStatsEveryMs;
        if (!first && m_shares)
            LOG_INFO("NPCs: %zu near us; looking for them took %.2f ms each time on average (%u times); shared %u "
                "attacks (shots and swings) and %u reloads", shared, m_shareMs / m_shares, m_shares, m_attacks,
                m_reloads);
        else if (!first)
            LOG_INFO("NPCs: copying %zu of the %zu the host shares; brought %u over from elsewhere; showed %u attacks "
                "(%u not shown) and %u reloads; killed %u; matched health %u times; played %u idles; gave %u "
                "weapons; stood up %u; brought back %u that died or fell here but not on the host (in 30 s); took "
                "%.2f ms a frame on average", m_entries.size(), shared, m_brought, m_attacksShown, m_attacksNotShown,
                m_reloadsShown, m_kills, m_healthSets, m_idles, m_weapons, m_stoodUp, m_deadHere,
                m_updates ? m_updateMs / m_updates : 0.0);
        uint32_t sitsRefused, getUpsRefused;
        SeatCounts(sitsRefused, getUpsRefused);
        if (!first && (sitsRefused || getUpsRefused || m_seatPutBacks))
            LOG_INFO("NPCs: in 30 s, %u copies kept from sitting where the host's NPC doesn't, %u kept from "
                "getting up while it sits, %u put back in their seat", sitsRefused, getUpsRefused, m_seatPutBacks);
        m_seatPutBacks = 0;
        if (!first && (m_madeCount || m_unmadeCount || !m_made.empty()))
            LOG_INFO("NPCs: %zu copies we made of ones the host's game made while playing or rolled differently "
                "(%zu of ours switched off for that); made %u, parked %u, dressed %u times (in 30 s); %zu parked now, "
                "%llu reused since the start", m_made.size(), m_rerolled.size(), m_madeCount, m_unmadeCount, m_dressed,
                std::get<0>(ParkedCounts()), std::get<2>(ParkedCounts()));
        if (!first && (m_holdsStarted || !m_heldActors.empty()))
            LOG_INFO("NPCs: holding %zu still that the host's game doesn't share (%u newly held in 30 s)",
                m_heldActors.size(), m_holdsStarted);
        m_holdsStarted = 0;
        m_madeCount = m_unmadeCount = m_dressed = 0;
        m_shareMs = m_updateMs = 0;
        m_shares = m_updates = m_brought = m_reloads = 0;
        m_attacks = m_attacksShown = m_attacksNotShown = m_kills = m_healthSets = m_idles = 0;
        m_deadHere = m_weapons = m_stoodUp = m_reloadsShown = 0;
    }
}
