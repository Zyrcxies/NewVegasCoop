// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#include "game/puppet.h"

#include "coop/clock.h"
#include "dev/inspect_text.h"
#include "game/game.h"
#include "game/inspector.h"
#include "game/mover.h"
#include "log.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace game
{
    namespace
    {
        constexpr uint32_t kWeaponCheckEveryMs = 250;
        constexpr uint32_t kDrawTakesMs = 800;
        constexpr uint32_t kShotWaitMs = 3000;
        constexpr uint32_t kWeaponRetriesBeforeBackoff = 3;
        constexpr uint32_t kWeaponRetryBackoffMs = 5000;
        constexpr float kPutBackDistance = 200;
        constexpr float kTurnAtLeast = 0.01f;
        constexpr float kEaseTurnPerSecond = 4.0f;   // radians, about 230 degrees a second
        constexpr float kEaseMovePerSecond = 180.0f;
        constexpr float kEaseCatchUp = 3.0f;   // per second, of the distance off
        constexpr uint32_t kPutBackPauseMs = 300;
        constexpr int kSpeedMultStep = 5;
        constexpr uint32_t kSpeedEveryMs = 150;
        constexpr float kPi = 3.14159265f;
        constexpr uint32_t kCopiedFlags = 0xFFBF;
        constexpr uint32_t kTakenMask = 0x030F;
        constexpr uint32_t kDirectionMask = 0x000F;

        float AngleDiff(float a, float b)
        {
            float d = std::fmod(a - b, 2 * kPi);
            if (d > kPi) d -= 2 * kPi;
            if (d < -kPi) d += 2 * kPi;
            return d;
        }
    }

    void Puppet::Start(std::string who, uint32_t statsEveryMs)
    {
        *this = Puppet();
        m_who = std::move(who);
        m_statsEveryMs = statsEveryMs;
    }

    void Puppet::Release(TESObjectREFR* actor)
    {
        if (actor)
            ReleaseMovementFlags(actor);
        m_asked = 0;
        m_waiting = false;
        if (actor && m_speedMult != 100)
            SetSpeedMult(actor, 100);
        m_speedMult = 100;
    }

    void Puppet::Update(TESObjectREFR* actor, const coop::Pose& want, uint32_t now, const coop::Pose* latest)
    {
        coop::Pose at;
        if (!actor || !GetPose(actor, at))
            return;
        auto finite = [](const coop::Pose& p) {
            return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) && std::isfinite(p.heading);
        };
        if (!finite(want))
        {
            if (m_badWants++ < 5)
                LOG_WARN("%s: skipped a target position with a broken value (%f %f %f)", m_who.c_str(), want.x, want.y,
                    want.z);
            return;
        }
        m_lastGood = want;
        m_hasLastGood = true;
        if (!finite(at))
        {
            ++m_badInARow;
            if (m_badSelf++ < 5 || m_badSelf % 100 == 0)
                LOG_WARN("%s: its own position had a broken value; put back at its player's (%.0f %.0f %.0f; %u times)",
                    m_who.c_str(), m_lastGood.x, m_lastGood.y, m_lastGood.z, m_badSelf);
            if (m_badInARow >= 10 && coop::IsDue(now, m_nextReset3D))
            {
                m_nextReset3D = now + 2000;
                LOG_WARN("%s: its position broke %u frames in a row; its 3D and physics rebuilt", m_who.c_str(),
                    m_badInARow);
                Reset3D(actor);
            }
            Move(actor, m_lastGood);
            return;
        }
        m_badInARow = 0;

        if (m_lastWantAt && now != m_lastWantAt)
        {
            float dt = static_cast<float>(now - m_lastWantAt) / 1000.0f;
            m_wantVx += ((want.x - m_lastWantX) / dt - m_wantVx) * 0.3f;
            m_wantVy += ((want.y - m_lastWantY) / dt - m_wantVy) * 0.3f;
        }
        m_lastWantX = want.x;
        m_lastWantY = want.y;
        m_lastWantAt = now;

        const coop::Pose& doing = latest && latest->space == at.space ? *latest : want;
        uint32_t theirs = (doing.moves & kCopiedFlags) | ((doing.flags & coop::Pose::kSneaking) ? coop::moves::kSneaking : 0);
        coop::Steer::Input in{at.x, at.y, want.x, want.y, m_wantVx, m_wantVy, want.heading, theirs, !m_isPlayer};
        uint32_t flags = m_steer.Flags(in);
        if (m_isPlayer && m_bodyFree && !m_steer.Moving())
        {
            flags &= ~(coop::moves::kTurnLeft | coop::moves::kTurnRight);
            if (static_cast<int32_t>(m_bodyTurnUntil - now) > 0)
                flags |= m_bodyTurnFlag;
        }
        if (m_steer.Moving() != m_wasMoving || (m_steer.Moving() && m_steer.Running() != m_wasRunning))
            ++m_gaitChanges;
        m_wasMoving = m_steer.Moving();
        m_wasRunning = m_steer.Running();
        float speed = std::sqrt(m_wantVx * m_wantVx + m_wantVy * m_wantVy);
        if (float run = CachedRunSpeed(actor); run > 0 && m_speedMult > 0)
            m_ownRunSpeed = run * 100.0f / static_cast<float>(m_speedMult);
        int base = 100;
        if (doing.runSpeed && m_ownRunSpeed > 0)
        {
            base = static_cast<int>(doing.runSpeed * 100.0f / m_ownRunSpeed + 0.5f);
            base = base < 30 ? 30 : base > 300 ? 300 : base;
        }
        int mult = base;
        if ((std::abs(mult - m_speedMult) >= kSpeedMultStep && now - m_speedSetAt >= kSpeedEveryMs) ||
            (mult == base && m_speedMult != base))
        {
            SetSpeedMult(actor, mult);
            m_speedMult = mult;
            m_speedSetAt = now;
            ++m_speedChanges;
        }
        if (latest && latest->space == at.space && speed > 60)
        {
            float bx = latest->x - at.x, by = latest->y - at.y;
            uint32_t behind = static_cast<uint32_t>(std::sqrt(bx * bx + by * by) / speed * 1000.0f);
            behind = behind > 2000 ? 2000 : behind;
            m_behindSum += behind;
            m_behindMax = behind > m_behindMax ? behind : m_behindMax;
            ++m_behindCount;
        }
        if (m_asked)
        {
            MoverState s = ReadMover(actor);
            ++m_checked;
            if (!s.askedOn)
                ++m_switchedOff;
            else if (s.asked != m_asked)
                ++m_replaced;
            else if ((s.flags & kDirectionMask) != (m_asked & kDirectionMask))
                ++m_ignored;
        }
        if ((flags & kTakenMask) != (m_asked & kTakenMask))
        {
            m_waiting = true;
            m_askedAt = now;
        }
        m_asked = flags;
        HoldMovementFlags(actor, flags);
        if (m_waiting && (ReadMover(actor).flags & kTakenMask) == (flags & kTakenMask))
        {
            uint32_t lag = now - m_askedAt;
            m_waiting = false;
            m_lagSum += lag;
            m_lagMax = lag > m_lagMax ? lag : m_lagMax;
            ++m_lagCount;
            if (lag > 250)
                LOG_INFO("%s: legs took %u ms to start moving %s", m_who.c_str(), lag,
                    dev::MoveFlagNames(flags).c_str());
        }

        bool jumping = (doing.moves & coop::moves::kJump) != 0;
        if (jumping && !m_jumping)
        {
            ++m_jumps;
            if (!Jump(actor))
                LOG_INFO("%s: couldn't jump (no physics controller)", m_who.c_str());
        }
        m_jumping = jumping;
        UpdateWeaponOut(actor, (doing.flags & coop::Pose::kWeaponOut) != 0 && !(doing.flags & coop::Pose::kPipBoy), now);
        UpdateAiming(actor, (doing.flags & coop::Pose::kAiming) != 0, now,
            (doing.flags & coop::Pose::kSneaking) != 0);
        {
            constexpr uint8_t kBlockIdle = 0xAA, kAim = 0x11;
            bool block = (doing.flags & coop::Pose::kBlocking) != 0 && (StanceFlags(actor) & coop::Pose::kWeaponOut);
            bool swinging = static_cast<int32_t>(m_blockPausedUntil - now) > 0;
            if (swinging)
                block = false;
            else if (block && !IsBlocking(actor))
                SetBlocking(actor, true);
            else if (!block && m_blockAsked)
                SetBlocking(actor, false);
            if (block && !PlaysGroup(actor, kBlockIdle) && coop::IsDue(now, m_nextBlock))
            {
                PlayLayerGroup(actor, kBlockIdle);
                m_nextBlock = now + 250;
            }
            else if (!block && !swinging && m_blockAsked && PlaysGroup(actor, kBlockIdle))
                PlayLayerGroup(actor, kAim);
            if (block != m_blockAsked)
                LOG_DEBUG("%s: %s", m_who.c_str(), block ? "blocks" : "stops blocking");
            m_blockAsked = block;
        }
        {
            constexpr uint32_t kPipboyExamine = 0x00022C11;
            bool pip = (doing.flags & coop::Pose::kPipBoy) != 0;
            bool playing = PlaysSequence(actor, "pipboy");
            if (pip && !playing && !(StanceFlags(actor) & coop::Pose::kWeaponOut) &&
                coop::IsDue(now, m_nextPipBoy))
            {
                if (m_pipBoy)
                    LOG_DEBUG("%s: Pip-Boy look ended by itself after %u ms (open %u ms, %s): started again",
                        m_who.c_str(), now - m_pipStartedAt, now - m_pipOpenedAt, m_pipFrozen ? "was held" : "wasn't held yet");
                PlayIdle(actor, kPipboyExamine);
                m_pipStartedAt = now;
                m_pipFrozen = false;
                m_nextPipBoy = now + 400;
            }
            else if (pip && playing && RaiseSequencePriority(actor, "pipboy", 60) > 0)
            {
                LOG_DEBUG("%s: Pip-Boy look restarted for its priority (open %u ms, %s)", m_who.c_str(),
                    now - m_pipOpenedAt, m_pipFrozen ? "was held" : "wasn't held yet");
                ResetAnimation(actor, 3);
                m_nextPipBoy = now + 100;
            }
            else if (pip && playing && !m_pipFrozen && now - m_pipStartedAt >= g_pipFreezeMs)
            {
                m_pipFrozen = SetSequenceSpeed(actor, "pipboy", 0.0f);
                m_pipElapsed = -1.0f;
                if (m_pipFrozen)
                    HoldSequenceElapsed(actor, "pipboy", m_pipElapsed);
            }
            else if (pip && playing && m_pipFrozen && m_pipElapsed >= 0)
                HoldSequenceElapsed(actor, "pipboy", m_pipElapsed);
            else if (!pip && playing && m_pipFrozen)
            {
                SetSequenceSpeed(actor, "pipboy", 1.0f);
                m_pipFrozen = false;
                m_pipElapsed = -1.0f;
                m_nextPipBoy = now + 1500;
            }
            else if (!pip && playing && coop::IsDue(now, m_nextPipBoy))
            {
                ResetAnimation(actor, 3);
                m_nextPipBoy = now + 400;
            }
            if (pip != m_pipBoy)
                LOG_DEBUG("%s: %s", m_who.c_str(), pip ? "looks at the Pip-Boy" : "puts the Pip-Boy down");
            if (pip && !m_pipBoy)
                m_pipOpenedAt = now;
            m_pipBoy = pip;
        }
        if (m_isPlayer)
            StopOwnIdles(actor, now);
        float face = want.heading;
        if (m_isPlayer)
        {
            constexpr float kHeadLead = 0.87f;
            bool free = g_headLook && !m_steer.Moving() &&
                !(doing.flags & (coop::Pose::kWeaponOut | coop::Pose::kThirdPerson));
            float dt = m_bodyAt ? (std::min)(0.1f, (now - m_bodyAt) / 1000.0f) : 0.0f;
            m_bodyAt = now ? now : 1;
            if (std::fabs(AngleDiff(want.heading, m_lookWas)) > 0.05f)
            {
                m_lookWas = want.heading;
                m_lookMovedAt = now;
            }
            float before = m_body;
            if (!m_bodySet || !free)
            {
                m_body = want.heading;
                m_bodySet = true;
            }
            else
            {
                float d = AngleDiff(want.heading, m_body);
                if (std::fabs(d) > kHeadLead)
                    m_body += d - std::copysign(kHeadLead, d);
                else if (now - m_lookMovedAt > 1500)
                    m_body += d * (std::min)(1.0f, dt * 3.0f);
                float turned = AngleDiff(m_body, before);
                if (std::fabs(turned) > 0.002f)
                {
                    m_bodyTurnUntil = now + 250;
                    m_bodyTurnFlag = turned > 0 ? coop::moves::kTurnRight : coop::moves::kTurnLeft;
                }
            }
            m_bodyFree = free;
            face = m_body;
        }
        if (static_cast<int32_t>(m_easeTurnsUntil - now) > 0)
        {
            // back from a seat's own moves: turn at a turning pace
            float step = kEaseTurnPerSecond * (std::min)(0.1f, (now - m_lastTurnAt) / 1000.0f);
            float d = AngleDiff(face, at.heading);
            if (std::fabs(d) > step)
                face = at.heading + std::copysign(step, d);
        }
        m_lastTurnAt = now;
        if (std::fabs(AngleDiff(at.heading, face)) > kTurnAtLeast)
            Turn(actor, face);

        float dx = at.x - want.x, dy = at.y - want.y;
        float error = std::sqrt(dx * dx + dy * dy);
        m_errorSum += error;
        m_errorMax = error > m_errorMax ? error : m_errorMax;
        ++m_frames;
        uint8_t stance = 0;
        int sitting = 0;
        Stance(actor, stance, sitting);
        bool own = LifeState(actor) != 0 || IsKnockedOut(actor) || sitting != 0;
        float sincePlaced = (std::min)(0.05f, (now - m_lastPlacedAt) / 1000.0f);
        if (!own)
            m_lastPlacedAt = now;
        if (!own)
        {
            if (error > kPutBackDistance * 3)
            {
                if (now - m_putBackAt >= kPutBackPauseMs)
                {
                    m_putBackAt = now;
                    Move(actor, want);
                    ++m_snaps;
                }
            }
            else
            {
                float dz = want.z - at.z;
                if (error > 0.5f || std::fabs(dz) > 2.0f)
                {
                    float x = want.x, y = want.y;
                    float step = (kEaseMovePerSecond + error * kEaseCatchUp) * sincePlaced;   // faster the further off
                    if (static_cast<int32_t>(m_easeTurnsUntil - now) > 0)
                        m_easing = true;
                    if (m_easing && error <= step)
                        m_easing = false;
                    if (m_easing)
                    {
                        // back from its own moves (a seat, a fall): walk onto the path
                        x = at.x + (want.x - at.x) * step / error;
                        y = at.y + (want.y - at.y) * step / error;
                    }
                    PlaceAt(actor, x, y, want.z);
                    ++m_placed;
                }
            }
        }
        LogStats(now);
    }

    void Puppet::ClearGear(TESObjectREFR* actor)
    {
        for (uint32_t id : m_worn)
            RemoveItem(actor, id);
        m_worn.clear();
        if (m_weaponOut)
        {
            SetWeaponOut(actor, false);
            m_weaponOut = false;
        }
    }

    void Puppet::SetGear(TESObjectREFR* actor, const std::vector<uint32_t>& gear)
    {
        auto has = [](const std::vector<uint32_t>& list, uint32_t id) {
            return std::find(list.begin(), list.end(), id) != list.end();
        };
        std::vector<uint32_t> worn;
        for (uint32_t id : m_worn)
            if (has(gear, id))
                worn.push_back(id);
            else
                RemoveItem(actor, id);
        bool changed = worn.size() != m_worn.size();
        for (uint32_t id : gear)
        {
            if (has(worn, id))
                continue;
            if (AddAndEquip(actor, id))
            {
                worn.push_back(id);
                changed = true;
            }
            else
                LOG_WARN("%s: item %08X isn't armour or a weapon in this game (mods differ?)", m_who.c_str(), id);
        }
        m_worn = std::move(worn);
        if (changed)
            LOG_DEBUG("%s now wears %zu items", m_who.c_str(), m_worn.size());
    }

    void Puppet::UpdateAiming(TESObjectREFR* actor, bool want, uint32_t now, bool sneaking)
    {
        if (want && !(StanceFlags(actor) & coop::Pose::kWeaponOut))
            want = false;
        if (want)
            m_aimOffSince = 0;
        else if (m_aimAsked)
        {
            if (!m_aimOffSince)
                m_aimOffSince = now ? now : 1;
            if (now - m_aimOffSince < 200)
                want = true;
        }
        if (want && m_aimAsked && sneaking != m_aimSneaking)
            m_restartAimAt = now + m_restartDelay;
        m_aimSneaking = sneaking;
        if (m_restartAimAt && static_cast<int32_t>(now - m_restartAimAt) >= 0)
        {
            m_restartAimAt = 0;
            if (want && IsAiming(actor))
            {
                SetAiming(actor, false);
                SetAiming(actor, true);
                LOG_DEBUG("%s: aimed again in the new stance after %s", m_who.c_str(), sneaking ? "crouching" : "standing up");
            }
        }
        bool is = IsAiming(actor);
        if (want == m_aimAsked && want == is && !coop::IsDue(now, m_nextAim))
            return;
        if (want != is)
            SetAiming(actor, want);
        if (want != m_aimAsked)
            LOG_DEBUG("%s: %s", m_who.c_str(), want ? "aims down the sights" : "stops aiming");
        m_aimAsked = want;
        m_nextAim = now + 300;
    }

    void Puppet::UpdateWeaponOut(TESObjectREFR* actor, bool want, uint32_t now)
    {
        if (!want && static_cast<int32_t>(m_drawnForShotsUntil - now) > 0)
            want = true;
        if (m_pendingShots && !InLoadingScreen() && Is3DLoaded(actor) && (StanceFlags(actor) & coop::Pose::kWeaponOut))
        {
            DropBlockForAttack(actor);
            PlayAttack(actor, m_worn, m_pendingShots);
            ++m_shotsLate;
            LOG_DEBUG("%s attacks (%u shots, held %u ms until its weapon was out)", m_who.c_str(), m_pendingShots,
                now - m_pendingSince);
            m_pendingShots = 0;
        }
        else if (m_pendingShots && now - m_pendingSince > kShotWaitMs)
        {
            ++m_shotsLost;
            LOG_INFO("%s: %u shots not shown: its weapon still wasn't out after %u ms", m_who.c_str(),
                m_pendingShots, now - m_pendingSince);
            m_pendingShots = 0;
        }
        if (want != m_weaponOut)
        {
            m_weaponRetries = 0;
            m_weaponOut = want;
            if (want && InScriptAnimation(actor))
                StopIdle(actor);
            SetAlert(actor, want);
            SetWeaponOut(actor, want);
            m_nextWeaponCheck = now + kDrawTakesMs;
            LOG_DEBUG("%s: told it to %s its weapon", m_who.c_str(), want ? "draw" : "put away");
            return;
        }
        if (!coop::IsDue(now, m_nextWeaponCheck))
            return;
        m_nextWeaponCheck = now + kWeaponCheckEveryMs;
        bool out = (StanceFlags(actor) & coop::Pose::kWeaponOut) != 0;
        if (out == want)
        {
            m_weaponRetries = 0;
            m_weaponTransitionSince = 0;
        }
        if (out != want)
        {
            int action = AnimAction(actor);
            if (action == 0 || action == 1)
            {
                if (!m_weaponTransitionSince)
                    m_weaponTransitionSince = now ? now : 1;
                if (now - m_weaponTransitionSince < 3000)
                    return;
            }
            m_weaponTransitionSince = 0;
        }
        if (out != want)
        {
            uint32_t ai = 0;
            AiStateBits(actor, ai);
            ++m_weaponRetries;
            if (m_weaponRetries <= kWeaponRetriesBeforeBackoff)
                LOG_INFO("%s: its weapon is %s but should be %s; telling it again (action %d, idle %08X, AI bits %u)",
                    m_who.c_str(), out ? "out" : "away", want ? "out" : "away", AnimAction(actor), PlayedIdle(actor),
                    ai);
            if (m_weaponBackoff && m_weaponRetries == kWeaponRetriesBeforeBackoff)
                LOG_INFO("%s: its own AI keeps changing its weapon; asking only every %u s from now", m_who.c_str(),
                    kWeaponRetryBackoffMs / 1000);
            if (want && InScriptAnimation(actor))
                StopIdle(actor);
            SetAlert(actor, want);
            SetWeaponOut(actor, want);
            m_nextWeaponCheck = now + (m_weaponBackoff && m_weaponRetries >= kWeaponRetriesBeforeBackoff ?
                kWeaponRetryBackoffMs : kDrawTakesMs);
        }
    }

    void Puppet::Attack(TESObjectREFR* actor, uint8_t shots, bool release, bool reload)
    {
        if (!actor)
            return;
        if (InLoadingScreen() || !Is3DLoaded(actor))
        {
            LOG_DEBUG("%s: %u shots%s dropped: loading, or its 3D isn't there", m_who.c_str(), shots,
                reload ? " and a reload" : "");
            return;
        }
        if (release)
        {
            ReleaseThrow(actor, m_worn);
            LOG_DEBUG("%s's throw left its hand", m_who.c_str());
            return;
        }
        if (!(StanceFlags(actor) & coop::Pose::kWeaponOut))
        {
            uint32_t now = GetTickCount();
            if (shots)
            {
                if (!m_pendingShots)
                    m_pendingSince = now;
                m_pendingShots = static_cast<uint8_t>((std::min)(255, m_pendingShots + shots));
            }
            m_drawnForShotsUntil = now + kShotWaitMs;
            if (!m_weaponOut)
            {
                m_weaponOut = true;
                if (InScriptAnimation(actor))
                    StopIdle(actor);
                SetAlert(actor, true);
                SetWeaponOut(actor, true);
            }
            LOG_DEBUG("%s: %u shots%s before its weapon is out: drawing it, shots held", m_who.c_str(), shots,
                reload ? " and a reload" : "");
            return;
        }
        if (shots)
        {
            DropBlockForAttack(actor);
            PlayAttack(actor, m_worn, shots);
            LOG_DEBUG("%s attacks (%u shots)", m_who.c_str(), shots);
        }
        if (reload)
            LOG_DEBUG("%s reloads%s", m_who.c_str(), Reload(actor, 1) ? "" : " (couldn't: no gun, or another plugin replaced the game's reload)");
    }

    void Puppet::DropBlockForAttack(TESObjectREFR* actor)
    {
        m_blockPausedUntil = GetTickCount() + 700;
        if (IsBlocking(actor))
            SetBlocking(actor, false);
    }

    void Puppet::ShowIdle(TESObjectREFR* actor, uint32_t idle, uint32_t now)
    {
        // the special idle its player plays; none: back to standing
        if (!actor)
            return;
        if (idle != m_idleShown)
        {
            m_idleShown = idle;
            m_idleAt = now;
            if (idle)
                PlayIdle(actor, idle);
            else
                ResetAnimation(actor, 3);
        }
        else if (idle && PlayingIdle(actor) != idle && now - m_idleAt > 300)
        {
            m_idleAt = now;   // ours ended early: again
            PlayIdle(actor, idle);
        }
    }

    void Puppet::StopOwnIdles(TESObjectREFR* actor, uint32_t now)
    {
        if (m_idleShown || !coop::IsDue(now, m_nextIdleCheck))
            return;
        m_nextIdleCheck = now + 250;
        if (PlaysSequence(actor, "idleanims") && !PlaysSequence(actor, "pipboy"))
        {
            if (m_idlesStopped++ < 5)
                LOG_DEBUG("%s: stopped one of its own idle animations", m_who.c_str());
            ResetAnimation(actor, 3);
        }
    }

    void Puppet::LogStats(uint32_t now)
    {
        if (!coop::IsDue(now, m_nextStats))
            return;
        bool first = m_nextStats == 0;
        m_nextStats = now + m_statsEveryMs;
        if (first || m_frames == 0)
            return;
        LOG_INFO("%s: off by %.0f on average (most %.0f) units; put back %u times (placed %u frames); jumped %u times; legs took %u ms "
            "on average (most %u) for %u changes", m_who.c_str(), m_errorSum / m_frames, m_errorMax, m_snaps, m_placed, m_jumps,
            m_lagCount ? m_lagSum / m_lagCount : 0, m_lagMax, m_lagCount);
        LOG_INFO("%s: %u ms behind their newest position on average (most %u) while moving; gait changed %u times; "
            "speed set %u times (now %d%%)", m_who.c_str(), m_behindCount ? m_behindSum / m_behindCount : 0, m_behindMax,
            m_gaitChanges, m_speedChanges, m_speedMult);
        if (m_switchedOff || m_replaced || m_ignored)
            LOG_INFO("%s: its AI switched our legs off %u times, replaced our moves %u times, and the game didn't "
                "use them %u times, in %u frames", m_who.c_str(), m_switchedOff, m_replaced, m_ignored, m_checked);
        m_errorSum = m_errorMax = 0;
        m_frames = m_snaps = m_lagMax = m_lagCount = m_lagSum = m_jumps = m_placed = 0;
        m_checked = m_switchedOff = m_replaced = m_ignored = 0;
        m_behindSum = m_behindMax = m_behindCount = m_gaitChanges = m_speedChanges = 0;
    }
}
