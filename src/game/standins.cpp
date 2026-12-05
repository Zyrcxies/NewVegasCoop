// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#include "game/standins.h"

#include "game/far_cells.h"
#include "game/far_interior.h"
#include "game/game.h"
#include "coop/clock.h"
#include "log.h"

#include <algorithm>
#include <cmath>

namespace game
{
    namespace
    {
        constexpr uint32_t kSpawnRetryMs = 5000;
        const std::string kDownedAnim = "Characters\\_Male\\IdleAnims\\dlcpittlayingonfloorinpain.kf";
        constexpr uint32_t kHoldSeatedMs = 100;
        constexpr uint32_t kAnimCheckMs = 500;
        constexpr uint32_t kAnimStuckMs = 1000;
        constexpr uint32_t kStatsEveryMs = 10000;
        constexpr uint32_t kCalmEveryMs = 1000;
        constexpr uint32_t kMaxLoadingMs = 5000;
        constexpr float kShowInside = 192;
        constexpr uint32_t kBringEveryMs = 1000;
    }

    bool StandIns::Shown(uint8_t playerId) const
    {
        auto e = m_entries.find(playerId);
        return e != m_entries.end() && e->second.ref && !e->second.farHidden && !e->second.elsewhere &&
            !m_leaving.count(playerId);
    }

    namespace
    {
        constexpr uint32_t kRedressEveryMs = 600000;
    }

    void StandIns::Leaving(uint8_t playerId, uint32_t now, uint32_t theirSpace)
    {
        coop::Pose pose;
        bool placed = false;
        if (auto e = m_entries.find(playerId); e != m_entries.end() && e->second.ref && GetPose(e->second.ref, pose))
            placed = true;
        uint32_t space = theirSpace ? theirSpace : placed ? pose.space : 0;
        m_leaving[playerId] = {now ? now : 1, space, pose.x, pose.y, placed};
        LOG_DEBUG("Player %u started through a load door or fast travel: their character fades out", playerId);
    }

    void StandIns::Update(const coop::Coop& coop, uint32_t now, const coop::Pose& myPose, bool cutscene)
    {
        const auto& remotes = coop.Remotes();

        for (auto it = m_entries.begin(); it != m_entries.end();)
        {
            if (remotes.count(it->first) || InMenu())
            {
                ++it;
                continue;
            }
            ShowOnMap(it->second, false);
            Park(Live(it->second), 0);
            it = m_entries.erase(it);
        }

        for (auto& [id, e] : m_entries)
            if (e.ref && !Live(e))
            {
                LOG_WARN("Player %u's character %08X is gone from the game (left in an unloaded place?); making a "
                    "new one", id, e.refId);
                ShowOnMap(e, false);
                e = Entry{};
            }

        for (auto& [id, remote] : remotes)
        {
            coop::Pose pose;
            bool known = remote.motion.Sample(now, pose);
            float apart = known ? std::hypot(pose.x - myPose.x, pose.y - myPose.y) : 0;
            bool tooFar = known && pose.space == myPose.space && apart > LoadedReach() - kShowInside &&
                !InFarCell(pose.x, pose.y);
            if (tooFar != m_tooFar[id])
            {
                m_tooFar[id] = tooFar;
                LOG_INFO("%s is %s (%.0f units away; shown within %.0f)", remote.name.c_str(), tooFar ?
                    "too far away to show" : "near enough to show again", apart, LoadedReach() - kShowInside);
            }
            bool elsewhere = known && pose.space != myPose.space;
            bool runHere = elsewhere && InRunPlace(pose.space, pose.x, pose.y);
            constexpr uint32_t kLeaveFadeMs = 300, kLeaveMaxMs = 15000, kLeaveLongestMs = 180000, kSilentMs = 1000;
            constexpr float kArrivedFar = 2000.0f;
            constexpr uint32_t kGoneQuietMs = 2500;
            if (uint32_t heard = remote.motion.HeardAt(); known && heard && now - heard > kGoneQuietMs &&
                !m_leaving.count(id))
            {
                auto e = m_entries.find(id);
                coop::Pose was;
                bool placed = e != m_entries.end() && e->second.ref && GetPose(e->second.ref, was);
                m_leaving[id] = {now ? now : 1, placed ? was.space : pose.space, was.x, was.y, placed, true};
                LOG_DEBUG("Player %u went quiet (a loading screen): their character fades out", id);
            }
            bool leaving = false;
            if (auto l = m_leaving.find(id); l != m_leaving.end())
            {
                uint32_t heard = remote.motion.HeardAt();
                bool silent = !heard || now - heard > kSilentMs;
                bool stayed = now - l->second.at > kLeaveMaxMs && !silent;
                if (silent)
                    l->second.wentSilent = true;
                bool arrived = known && !silent && (l->second.wentSilent || (l->second.placed &&
                    pose.space == l->second.space && std::hypot(pose.x - l->second.x, pose.y - l->second.y) > kArrivedFar));
                if (stayed || arrived || now - l->second.at > kLeaveLongestMs ||
                    (known && l->second.space && pose.space != l->second.space))
                {
                    m_leaving.erase(l);
                    // over before the fade finished: show it again
                    auto e = m_entries.find(id);
                    if (e != m_entries.end() && e->second.ref && Live(e->second) && !e->second.farHidden)
                    {
                        SetActorAlpha(e->second.ref, e->second.hidden ? 0.0f : 1.0f);
                        LOG_INFO("%s's character shown again where they are", remote.name.c_str());
                    }
                }
                else
                {
                    leaving = true;
                    auto e = m_entries.find(id);
                    if (e != m_entries.end() && e->second.ref && Live(e->second) && !e->second.farHidden &&
                        now - l->second.at < kLeaveFadeMs)
                    {
                        SetActorAlpha(e->second.ref, 1.0f - static_cast<float>(now - l->second.at) / kLeaveFadeMs);
                        leaving = false;
                    }
                }
            }
            if (!known || (elsewhere && !runHere) || tooFar || leaving)
            {
                if (auto it = m_entries.find(id); it != m_entries.end())
                {
                    ShowOnMap(it->second, false);
                    Entry& away = it->second;
                    bool elsewhere = known && pose.space != myPose.space;
                    if ((tooFar || elsewhere || leaving) && away.ref && Live(away) && !away.farHidden)
                    {
                        SetActorAlpha(away.ref, 0.0f);
                        SetCulled(away.ref, true);
                        SetCollision(away.ref, false);
                        away.farHidden = true;
                        LOG_INFO("%s's character hidden while %s", remote.name.c_str(),
                            leaving ? "they go through a door or fast travel" : elsewhere ? "they're in another place" : "out of reach");
                    }
                }
                continue;
            }

            Entry& e = m_entries[id];
            auto looks = coop.Looks().find(id);
            if (!e.ref)
            {
                const net::PlayerLooks* with = looks != coop.Looks().end() ? &looks->second : nullptr;
                if (!Spawn(remote, e, now, with))
                    continue;
                if (with)
                    e.looksSeen = coop.LooksChanges();
            }
            if (e.loading)
            {
                bool loaded = Is3DLoaded(e.ref);
                if (!loaded && now - e.spawnedAt < kMaxLoadingMs)
                    continue;
                e.loading = false;
                LOG_DEBUG("%s's character %s after %u ms", remote.name.c_str(),
                    loaded ? "is loaded" : "still isn't loaded; carrying on", now - e.spawnedAt);
                MakeCompanion(e.ref);
            }
            if (e.farHidden)
            {
                Move(e.ref, pose);
                SetActorAlpha(e.ref, e.hidden ? 0.0f : 1.0f);
                SetCulled(e.ref, false);
                float dx = pose.x - myPose.x, dy = pose.y - myPose.y;
                e.apartFirst = pose.space == myPose.space && dx * dx + dy * dy < 80.0f * 80.0f;
                SetCollision(e.ref, !e.ghost && !e.apartFirst);
                e.farHidden = false;
                LOG_INFO("%s's character shown again where they are%s", remote.name.c_str(),
                    e.apartFirst ? " (on our spot: not solid until we're apart)" : "");
            }
            if (e.apartFirst)
            {
                float dx = pose.x - myPose.x, dy = pose.y - myPose.y;
                if (pose.space != myPose.space || dx * dx + dy * dy > 100.0f * 100.0f)
                {
                    e.apartFirst = false;
                    SetCollision(e.ref, !e.ghost);
                    LOG_DEBUG("%s's character is solid again (we're apart)", remote.name.c_str());
                }
            }
            e.elsewhere = elsewhere;
            if (Is3DLoaded(e.ref))
                SetPassThrough(e.ref, !coop.PlayersCollide());
            ShowOnMap(e, !runHere);
            SetOnCompass(e.ref, !runHere);

            bool ghost = e.downed || !e.anim.empty();
            if (ghost != e.ghost)
            {
                SetCollision(e.ref, !ghost && !e.apartFirst);
                e.ghost = ghost;
                LOG_DEBUG("%s's character %s", remote.name.c_str(), ghost ? "goes through everyone" : "collides again");
            }
            if (cutscene != e.hidden)
            {
                SetActorAlpha(e.ref, cutscene ? 0.0f : 1.0f);
                e.hidden = cutscene;
                LOG_INFO("%s's character is %s (cutscene)", remote.name.c_str(), cutscene ? "hidden" : "shown again");
            }

            if (e.looksSeen != coop.LooksChanges() && coop::IsDue(now, e.nextLooksAt))
            {
                if (looks != coop.Looks().end())
                {
                    e.looksSeen = coop.LooksChanges();
                    e.nextLooksAt = now + 2000;
                    bool remade = false;
                    if (!ApplyLooks(e.ref, looks->second, &remade))
                        LOG_WARN("Looks: couldn't make %s's character look like them", remote.name.c_str());
                    else if (remade)
                    {
                        e.face.Made(reinterpret_cast<uintptr_t>(FaceNode(e.ref)), now);
                        if (!e.redressedAt || now - e.redressedAt > kRedressEveryMs)
                            e.redressAt = (now + 3000) ? now + 3000 : 1;
                    }
                }
            }
            if (e.face.TimeToLook(now))
            {
                auto head = reinterpret_cast<uintptr_t>(FaceNode(e.ref));
                if (e.face.Check(head, looks != coop.Looks().end() && e.looksSeen == coop.LooksChanges(), now) &&
                    RemakeFace(e.ref))
                {
                    e.face.Made(head, now);
                    LOG_INFO("Looks: %s's character's face given its skin tone (the game made its head again: %08X)",
                        remote.name.c_str(), static_cast<uint32_t>(head));
                    if (!e.redressedAt || now - e.redressedAt > kRedressEveryMs)
                        e.redressAt = (now + 3000) ? now + 3000 : 1;
                }
            }
            if (e.redressAt && coop::IsDue(now, e.redressAt))
            {
                e.redressAt = 0;
                e.redressedAt = now ? now : 1;
                if (e.hasGear)
                {
                    e.puppet.ClearGear(e.ref);
                    e.hasGear = false;
                    LOG_INFO("Looks: %s's character dressed again after its new head", remote.name.c_str());
                }
            }

            if ((!e.hasGear || e.gearChanges != remote.gearChanges) && !InventoryBusy(e.ref))
            {
                e.puppet.SetGear(e.ref, remote.gear);
                e.hasGear = true;
                e.gearChanges = remote.gearChanges;
            }
            if (coop::IsDue(now, e.nextCalmAt))
            {
                e.nextCalmAt = now + kCalmEveryMs;
                StopFighting(e.ref);
            }

            if (remote.Downed() != e.downed)
            {
                e.downed = remote.Downed();
                if (e.downed)
                {
                    SetEssential(e.ref, true);
                    Notify((remote.name + " is down! Hold the activate key next to them to revive").c_str());
                }
                else
                {
                    ChangeHealth(e.ref, MaxHealth(e.ref) - Health(e.ref));
                    SetEssential(e.ref, false);
                }
                LOG_INFO("%s's character is %s", remote.name.c_str(), e.downed ? "down" : "back up");
            }

            coop::Pose current;
            if (!GetPose(e.ref, current) || current.space != pose.space ||
                std::hypot(current.x - pose.x, current.y - pose.y) > coop::kTeleportDistance)
            {
                if (!coop::IsDue(now, e.nextBringAt))
                    continue;
                e.nextBringAt = now + kBringEveryMs;
                bool read = GetPose(e.ref, current);
                if (runHere)
                    MoveIntoPlace(e.ref, pose);
                else
                {
                    BringToPlayer(e.ref);
                    Move(e.ref, pose);
                }
                LOG_INFO("Brought %s's character to %s (%s)", remote.name.c_str(), runHere ? "the interior we run for them" :
                    "this place", !read ? "couldn't read where it is" :
                    current.space != pose.space ? "it was in another place" : "it was too far from them");
                continue;
            }
            auto mod = coop.ModAnims().find(id);
            const std::vector<std::string> noAnims;
            const std::vector<std::string>& wantAnims = mod != coop.ModAnims().end() ? mod->second : noAnims;
            {
                size_t was = e.modAnims.size();
                for (const std::string& path : wantAnims)
                    if (std::find(e.modAnims.begin(), e.modAnims.end(), path) == e.modAnims.end())
                    {
                        SetAnimOverride(e.ref, path, true);
                        e.modAnims.push_back(path);
                    }
                if (e.animGear != remote.gearChanges)
                {
                    bool allGone = true;
                    for (auto it = e.modAnims.begin(); it != e.modAnims.end();)
                    {
                        bool wanted = std::find(wantAnims.begin(), wantAnims.end(), *it) != wantAnims.end();
                        if (wanted)
                        {
                            ++it;
                            continue;
                        }
                        if (IsPlayingAnimFile(e.ref, *it, false))
                        {
                            allGone = false;
                            ++it;
                            continue;
                        }
                        SetAnimOverride(e.ref, *it, false);
                        it = e.modAnims.erase(it);
                    }
                    if (allGone)
                    {
                        e.animGear = remote.gearChanges;
                        e.animStuckSince = 0;
                    }
                    else if (!e.animStuckSince)
                        e.animStuckSince = now ? now : 1;
                    else if (now - e.animStuckSince > kAnimStuckMs)
                    {
                        // the old gear's aim layers stay on between aims: stop them so they can go
                        for (const std::string& path : e.modAnims)
                            if (std::find(wantAnims.begin(), wantAnims.end(), path) == wantAnims.end())
                            {
                                StopAnimFile(e.ref, path);
                                LOG_DEBUG("%s's character: stopped %s (old gear's, still on)", remote.name.c_str(), path.c_str());
                            }
                        e.animStuckSince = now;
                    }
                }
                if (e.modAnims.size() != was)
                    LOG_DEBUG("%s's character: %zu animations from mods (was %zu)", remote.name.c_str(),
                        e.modAnims.size(), was);
            }
            if (Furniture(coop, id, e, pose, now))
                continue;
            coop::Pose target = pose;
            coop::Pose latest;
            e.puppet.Update(e.ref, target, now, remote.motion.Newest(latest) ? &latest : nullptr);
            e.puppet.ShowIdle(e.ref, remote.idle, now);
            SetPitch(e.ref, pose.pitch);
            if ((remote.crippled != e.crippledShown || coop::IsDue(now, e.nextCrippledAt)) && !InLoadingScreen() &&
                Is3DLoaded(e.ref))
            {
                if (remote.crippled != e.crippledShown)
                    LOG_DEBUG("%s's character: crippled limbs %02X", remote.name.c_str(), remote.crippled);
                SetCrippledLimbs(e.ref, remote.crippled);
                e.crippledShown = remote.crippled;
                e.nextCrippledAt = now + 5000;
            }
            bool weaponOut = (pose.flags & coop::Pose::kWeaponOut) != 0;
            bool lookAhead = (pose.flags & coop::Pose::kThirdPerson) && !weaponOut;
            PuppetLook(e.ref, lookAhead ? 0.0f : pose.pitch, pose.heading, weaponOut);
            if (coop::IsDue(now, e.nextBufferLog))
            {
                e.nextBufferLog = now + 30000;
                LOG_DEBUG("%s's character: smoothing buffer %u ms", remote.name.c_str(), remote.motion.DelayMs());
            }
        }
    }

    bool StandIns::Spawn(const coop::RemotePlayer& remote, Entry& e, uint32_t now, const net::PlayerLooks* looks)
    {
        if (!coop::IsDue(now, e.retryAt))
            return false;
        e.ref = SpawnStandIn(remote.name.c_str(), looks);
        SetPersistent(e.ref, true);
        if (!e.ref)
        {
            LOG_ERROR("Couldn't create a character for %s, retrying in %u s", remote.name.c_str(), kSpawnRetryMs / 1000);
            e.retryAt = now + kSpawnRetryMs;
            return false;
        }
        e.refId = RefId(e.ref);
        SetPuppetTurns(e.refId, true);
        LOG_INFO("Created %s's character (ref %08X)", remote.name.c_str(), e.refId);
        e.puppet.Start(remote.name + "'s character", kStatsEveryMs);
        e.puppet.SetPlayer(true);
        e.puppet.SetWeaponBackoff(false);
        e.hasGear = false;
        e.downed = false;
        e.loading = true;
        e.spawnedAt = now;
        return true;
    }

    void StandIns::RemoveAll()
    {
        if (m_entries.empty() || InMenu())
            return;
        for (auto& [_, e] : m_entries)
        {
            ShowOnMap(e, false);
            Park(Live(e), 0);
        }
        m_entries.clear();
    }

    void StandIns::Forget()
    {
        for (auto& [_, e] : m_entries)
            SetPuppetTurns(e.refId, false);
        m_entries.clear();
    }

    std::vector<uint32_t> StandIns::RefIds() const
    {
        std::vector<uint32_t> ids;
        for (auto& [_, e] : m_entries)
        {
            if (e.refId)
                ids.push_back(e.refId);
        }
        return ids;
    }

    bool StandIns::Furniture(const coop::Coop& coop, uint8_t id, Entry& e, const coop::Pose& pose, uint32_t now)
    {
        auto it = coop.Anims().find(id);
        const std::string want = e.downed ? kDownedAnim : it != coop.Anims().end() ? it->second : std::string();
        if (want != e.anim)
        {
            if (!e.anim.empty())
                StopAnimFile(e.ref, e.anim);
            if (!want.empty())
            {
                e.puppet.Release(e.ref);
                Move(e.ref, pose);
                PlayAnimFile(e.ref, want);
            }
            LOG_INFO("%s's character %s %s", coop.NameOf(id).c_str(), want.empty() ? "stops" : "plays",
                want.empty() ? e.anim.c_str() : want.c_str());
            e.anim = want;
            e.nextHoldAt = now;
            e.nextAnimCheckAt = now + kAnimCheckMs;
        }
        if (!e.anim.empty() && coop::IsDue(now, e.nextAnimCheckAt))
        {
            e.nextAnimCheckAt = now + kAnimCheckMs;
            if (!IsPlayingAnimFile(e.ref, e.anim))
            {
                LOG_DEBUG("%s's character isn't playing %s; again", coop.NameOf(id).c_str(), e.anim.c_str());
                PlayAnimFile(e.ref, e.anim);
            }
        }
        if (!e.anim.empty() && coop::IsDue(now, e.nextHoldAt))
        {
            e.nextHoldAt = now + kHoldSeatedMs;
            Move(e.ref, pose);
        }
        return !e.anim.empty();
    }

    void StandIns::ShowOnMap(Entry& e, bool on)
    {
        if (e.onMap == on || !e.ref)
            return;
        SetRefMapMarker(e.ref, on);
        if (!on)
            SetOnCompass(e.ref, false);
        e.onMap = on;
        LOG_DEBUG("Map: character %08X %s", e.refId, on ? "shown" : "no longer shown");
    }

    TESObjectREFR* StandIns::Live(const Entry& e)
    {
        return e.ref && LookupRef(e.refId) == e.ref ? e.ref : nullptr;
    }

    void StandIns::Attack(uint8_t playerId, uint8_t shots, bool release, bool reload)
    {
        auto it = m_entries.find(playerId);
        if (it != m_entries.end() && Live(it->second) && !it->second.loading && !it->second.downed &&
            !it->second.farHidden && !it->second.elsewhere)
            it->second.puppet.Attack(it->second.ref, shots, release, reload);
    }

    TESObjectREFR* StandIns::Character(uint8_t playerId) const
    {
        auto it = m_entries.find(playerId);
        return it == m_entries.end() ? nullptr : Live(it->second);
    }

    int StandIns::PlayerIdOf(const TESObjectREFR* ref) const
    {
        for (auto& [id, e] : m_entries)
            if (ref && e.ref == ref)
                return id;
        return -1;
    }
}
