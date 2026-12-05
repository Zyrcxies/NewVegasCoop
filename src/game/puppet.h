// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#pragma once

#include "coop/smoothing.h"
#include "coop/steer.h"

#include <cstdint>
#include <string>
#include <vector>

class TESObjectREFR;

namespace game
{
    class Puppet
    {
    public:
        void Start(std::string who, uint32_t statsEveryMs);
        void SetPlayer(bool player) { m_isPlayer = player; }
        void SetWeaponBackoff(bool on) { m_weaponBackoff = on; }
        void Release(TESObjectREFR* actor);
        void EaseTurns(uint32_t until, uint32_t now) { m_easeTurnsUntil = until; m_lastTurnAt = m_lastPlacedAt = now; }
        void ShowIdle(TESObjectREFR* actor, uint32_t idle, uint32_t now);
        void Update(TESObjectREFR* actor, const coop::Pose& want, uint32_t now, const coop::Pose* latest = nullptr);
        void SetGear(TESObjectREFR* actor, const std::vector<uint32_t>& gear);
        void ClearGear(TESObjectREFR* actor);
        void Attack(TESObjectREFR* actor, uint8_t shots, bool release = false, bool reload = false);

    private:
        void UpdateWeaponOut(TESObjectREFR* actor, bool want, uint32_t now);
        void UpdateAiming(TESObjectREFR* actor, bool want, uint32_t now, bool sneaking);
        void LogStats(uint32_t now);

        std::string m_who;
        uint32_t m_statsEveryMs = 1000;
        coop::Steer m_steer;
        float m_lastWantX = 0, m_lastWantY = 0, m_wantVx = 0, m_wantVy = 0;
        uint32_t m_lastWantAt = 0;
        bool m_jumping = false;
        bool m_aimAsked = false;
        bool m_aimSneaking = false;
        bool m_blockAsked = false;
        uint32_t m_nextBlock = 0;
        bool m_pipBoy = false;
        bool m_isPlayer = false;
        bool m_bodySet = false;
        float m_body = 0, m_lookWas = 0;
        uint32_t m_easeTurnsUntil = 0, m_lastTurnAt = 0, m_lastPlacedAt = 0;
        bool m_easing = false;
        uint32_t m_idleShown = 0, m_idleAt = 0;   // the special animation its player plays, since when
        uint32_t m_lookMovedAt = 0, m_bodyAt = 0;
        bool m_bodyFree = false;
        uint32_t m_bodyTurnUntil = 0, m_bodyTurnFlag = 0;
        bool m_pipFrozen = false;
        uint32_t m_pipStartedAt = 0;
        uint32_t m_pipOpenedAt = 0;
        float m_pipElapsed = -1.0f;
        uint32_t m_aimOffSince = 0, m_restartAimAt = 0;
    public:
        static constexpr uint32_t m_restartDelay = 80;
    private:
        uint32_t m_blockPausedUntil = 0, m_nextIdleCheck = 0, m_idlesStopped = 0;
        void DropBlockForAttack(TESObjectREFR* actor);
        void StopOwnIdles(TESObjectREFR* actor, uint32_t now);
        uint32_t m_nextPipBoy = 0;
        uint32_t m_placed = 0;
        uint32_t m_nextAim = 0;
        uint32_t m_putBackAt = 0;
        std::vector<uint32_t> m_worn;
        bool m_weaponOut = false;
        uint8_t m_pendingShots = 0;
        uint32_t m_weaponRetries = 0;
        bool m_weaponBackoff = true;
        uint32_t m_weaponTransitionSince = 0;
        coop::Pose m_lastGood{};
        bool m_hasLastGood = false;
        uint32_t m_badWants = 0, m_badSelf = 0;
        uint32_t m_badInARow = 0, m_nextReset3D = 0;
        uint32_t m_pendingSince = 0;
        uint32_t m_drawnForShotsUntil = 0;
        uint32_t m_shotsLate = 0, m_shotsLost = 0;
        uint32_t m_nextWeaponCheck = 0;
        uint32_t m_asked = 0, m_askedAt = 0;
        bool m_waiting = false;
        uint32_t m_nextStats = 0;
        float m_errorSum = 0, m_errorMax = 0;
        uint32_t m_frames = 0, m_snaps = 0, m_lagMax = 0, m_lagCount = 0, m_lagSum = 0, m_jumps = 0;
        uint32_t m_checked = 0, m_switchedOff = 0, m_replaced = 0, m_ignored = 0;
        uint32_t m_behindSum = 0, m_behindMax = 0, m_behindCount = 0, m_gaitChanges = 0, m_speedChanges = 0;
        bool m_wasMoving = false, m_wasRunning = false;
        int m_speedMult = 100;
        uint32_t m_speedSetAt = 0;
        float m_ownRunSpeed = 0;
    };
}
