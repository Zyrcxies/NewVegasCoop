// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#pragma once

#include "coop/copy_kill.h"

#include "coop/coop.h"
#include "coop/given_rounds.h"
#include "coop/holds.h"
#include "coop/shot_counter.h"
#include "game/game.h"
#include "game/body_sync.h"
#include "game/puppet.h"

#include <cstdint>
#include <map>
#include <set>
#include <vector>

class TESObjectREFR;

namespace game
{
    class StandIns;

    class Npcs
    {
    public:
        void Share(coop::Coop& coop, uint32_t now, const coop::Pose& myPose, const StandIns& standIns);
        void Update(coop::Coop& coop, uint32_t now, const coop::Pose& myPose, const StandIns& standIns);
        void Pushes(coop::Coop& coop, uint32_t now, bool host);
        void Attack(uint32_t ref, uint8_t shots, bool reload, bool release = false);
        void CheckDesyncs(coop::Coop& coop, uint32_t now, const coop::Pose& myPose);
        bool IsHeld(uint32_t ref) const { return m_holds.IsHeld(ref); }
        void ReleaseAll();
        void Forget();
        void AfterLoad(uint32_t now);
        std::vector<uint32_t> MadeRefIds() const;
        static void LabCopySteps(uint32_t steps) { s_labSteps = steps; }
        uint32_t HostRefOf(uint32_t ourRef) const;
        bool HostShares(const coop::Coop& coop, uint32_t ourRef) const;
        TESObjectREFR* Local(uint32_t hostRef) const { return Find(hostRef); }
        TESObjectREFR* OurRefOf(uint32_t hostRef) const { return Find(hostRef); }
        TESObjectREFR* BodyOf(uint32_t hostRef, uint32_t now) const;

    private:
        struct Entry
        {
            Puppet puppet;
            uint32_t nextCalmCheck = 0, calmed = 0;
            uint32_t nextBringAt = 0;
            float hostHealth = -1;
            float ownMaxHealth = 0;
            uint32_t idle = 0;
            uint32_t weapon = 0;
            uint32_t gaveWeapon = 0;
            uint32_t nextWeaponCheck = 0;
            uint32_t weaponGifts = 0;
            uint32_t allGifts = 0;
            coop::GivenRounds rounds;
            uint32_t nextSitCheck = 0, nextSitTry = 0, nextGetUp = 0;
            uint32_t sitStartedAt = 0, seatStuckSince = 0;
            bool getUpTried = false;
            bool seatHeld = false;
            uint32_t seatedAt = 0, loopMissingSince = 0;
            bool puppetPaused = false;
            bool sitStraightIn = false;
            uint8_t lastSeatPhase = 0, hostSeatPhase = 0;
            uint32_t sitDue = 0, upAt = 0;   // when the copy starts sitting down; when it finished getting up
            coop::Pose seatPose;   // where it settled in the seat
            uint32_t nextHealthFix = 0;
            uint32_t driftSince = 0;
            uint32_t gearChanges = 0;
            uint32_t nextGearCheck = 0;
            uint32_t dressings = 0;
        };
        void UpdateCopies(coop::Coop& coop, uint32_t now, const coop::Pose& myPose, const StandIns& standIns);
        void HoldUnshared(coop::Coop& coop, uint32_t now, const coop::Pose& myPose, const StandIns& standIns);
        void AskWhereHeldAre(coop::Coop& coop, uint32_t now, const coop::Pose& myPose);
        std::map<uint32_t, uint32_t> m_spotAskedAt;
        static constexpr uint32_t kSpotAskEveryMs = 10000;
        void LetGoOfHold(const coop::Holds::Released& held, bool nowOurCopy);
        void ReleaseHolds();
        struct Held
        {
            Puppet puppet;
            coop::Pose spot;
            bool restrainedByUs = false;
            bool away = false;
        };
        coop::Holds m_holds;
        std::map<uint32_t, Held> m_heldActors;
        std::vector<uint32_t> m_heldDeaths;   // held ones that died here, for the host
        std::set<uint32_t> m_deathsSent;
        // switched-off actors are moved far below: a shot in flight at one crashes in Hit::ApplyDamageEffects
        std::map<uint32_t, coop::Pose> m_stowed;
        void Stow(TESObjectREFR* actor);
        void Unstow(TESObjectREFR* actor);
        std::set<uint32_t> m_hiddenUnshared;
        std::map<uint32_t, uint32_t> m_aloneSince;
        void ShowHiddenUnshared();
        uint32_t m_nextHoldLook = 0, m_holdsStarted = 0;
        TESObjectREFR* Find(uint32_t ref) const;
        TESObjectREFR* Make(uint32_t ref, const coop::RemoteNpc& npc, const coop::Pose& pose, uint32_t now);
        void Unmake(uint32_t ref);
        void Release(uint32_t ref);
        struct TakeBack
        {
            uint32_t ourRef = 0;
            uint32_t weapon = 0;
            coop::GivenRounds rounds;
        };
        void TakeBackGifts(TESObjectREFR* actor, TakeBack& gifts);
        void TakeBackWhenClosed();
        std::vector<TakeBack> m_takeBacks;
        void LogStats(uint32_t now, size_t shared);
        uint32_t m_nextDesyncCheck = 0, m_nextDesyncLog = 0, m_desyncLooks = 0, m_desyncSeen = 0;

        std::map<uint32_t, Entry> m_entries;
        std::vector<TESObjectREFR*> m_nearby;
        struct Watched
        {
            int action = -1;
            GunState gun;
            coop::ShotCounter shotCounter;
            uint32_t nextGearAt = 0;
            uint32_t nextGunCheck = 0;
            bool isGun = false;
            bool weaponWasOut = false;
            uint16_t limbs = 0, exploded = 0;
            uint32_t diedAt = 0;
            uint32_t nextLootAt = 0;
            uint8_t pile = 0;
            uint32_t seatMoveIdle = 0;   // its sit-down or get-up animation, not an idle to copy
            net::NpcState last;
            uint32_t lastSpace = 0;
            uint32_t leftAt = 0;
            bool leftSaid = false;
        };
        static constexpr uint32_t kLeftWordMs = 2000;
        struct HostSpot
        {
            coop::Pose pose;
            uint32_t at = 0;
        };
        std::map<uint32_t, HostSpot> m_lastHostSpot;
        static constexpr uint32_t kHostSpotMs = 10000;
        void AnswerSpotAsks(coop::Coop& coop);
        struct Made
        {
            uint32_t localId = 0;
            uint32_t loadedAt = 0;
            uint32_t from = 0;
        };
        std::map<uint32_t, Made> m_made;
        std::set<uint32_t> m_rerolled;
        std::map<uint32_t, uint32_t> m_nextAway;
        static constexpr uint32_t kAwayEveryMs = 5000;
        bool OursIsMade(uint32_t ref) const;
        static inline uint32_t s_labSteps = 15;
        uint32_t m_nextMakeAt = 0;
        uint32_t m_lastMakeLook = 0;
        uint32_t m_nextLimbHeal = 0, m_limbsHealed = 0;
        std::set<uint32_t> m_keptOwnRoll;
        std::map<uint32_t, uint8_t> m_reviveTries;
        std::set<uint32_t> m_hostDead;
        uint32_t m_strayLookAt = 0;
        uint32_t m_nextStrayLook = 0;
        void PutBackStowedFromSave(float range);
        std::map<uint32_t, uint8_t> m_reKills;
        std::map<uint32_t, uint32_t> m_lastFight;
        std::map<uint32_t, SeatState> m_sentSeats;
        uint32_t m_madeCount = 0, m_unmadeCount = 0, m_dressed = 0;
        std::map<uint32_t, Watched> m_watched;
        std::map<uint32_t, bool> m_talkHeld;
    public:
        void ReleaseTalkHolds()
        {
            for (const auto& [ref, ours] : m_talkHeld)
                if (TESObjectREFR* actor = LookupRef(ref); ours && actor && IsActor(actor))
                    SetRestrained(actor, false);
            m_talkHeld.clear();
        }
    private:
        std::map<uint32_t, uint32_t> m_lastShared;
        static constexpr uint32_t kShareGraceMs = 8000;
        static constexpr float kHostNearForOwnSpawns = 4000.0f;
        static constexpr float kIdleNearUs = 2500.0f;
        bool SharedRecently(uint32_t ref, uint32_t now) const;
        bool m_saidAiRunning = false;
        std::map<uint32_t, coop::CopyKill> m_killed;
        std::map<uint32_t, uint32_t> m_nextRevive;
        struct SwitchedOff { uint32_t since = 0; uint32_t nextTry = 0; uint32_t tries = 0; };
        std::map<uint32_t, SwitchedOff> m_switchedOff;
        std::map<uint32_t, uint32_t> m_localDeaths;
        std::set<uint32_t> m_piled;
        std::set<uint32_t> m_knockedHere, m_tippedHere;
        std::map<uint32_t, uint32_t> m_hostFellAt;
        uint32_t m_nextPushWatch = 0;
    public:
        void UpdateBodies(coop::Coop& coop, const coop::Pose& me, uint32_t now) { m_bodies.Update(coop, *this, me, now); }
    private:
        BodySync m_bodies;
        uint32_t m_nextShare = 0;
        uint32_t m_nextStats = 0;
        uint32_t m_brought = 0;
        double m_shareMs = 0;
        uint32_t m_shares = 0;
        double m_updateMs = 0;
        uint32_t m_updates = 0;
        uint32_t m_attacks = 0, m_attacksShown = 0, m_attacksNotShown = 0, m_kills = 0, m_healthSets = 0;
        uint32_t m_idles = 0, m_deadHere = 0, m_weapons = 0, m_reloads = 0, m_stoodUp = 0, m_reloadsShown = 0;
        uint32_t m_seatPutBacks = 0;
        bool m_warnedFull = false;
        bool m_foundNone = true;
        uint32_t m_nextCapNote = 0;
    };
}
