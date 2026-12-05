// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#include "game/game.h"
#include "game/far_interior.h"
#include "game/ragdoll.h"
#include "game/internal.h"
#include "game/level_up.h"
#include "game/perk_menu.h"
#include "coop/gear_lockers.h"
#include "coop/inventory_gate.h"
#include "coop/activator_uses.h"
#include "coop/chat.h"
#include "coop/chat_history.h"
#include "coop/quests.h"
#include "coop/talk_log.h"
#include "coop/vats_feel.h"
#include "coop/balance.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <utility>
#include <array>
#include <cctype>
#include <cmath>
#include <mutex>
#include <deque>
#include <functional>
#include <unordered_map>
#include <intrin.h>

#include "coop/attack_versions.h"
#include "coop/parked_actors.h"
#include "coop/clock.h"
#include "coop/shot_counter.h"
#include "game/addresses.h"
#include "game/mover.h"
#include "log.h"

#include "nvse/PluginAPI.h"
#include "nvse/GameForms.h"
#include "nvse/GameObjects.h"
#include "nvse/GameProcess.h"

#include <map>
#include <set>
#include <string>

extern const _FormHeap_Free FormHeap_Free = reinterpret_cast<_FormHeap_Free>(game::addr::kFormHeapFree);

namespace game
{
    TESObjectREFR* Player()
    {
        return *reinterpret_cast<TESObjectREFR**>(addr::kThePlayer);
    }

    TESForm* LookupForm(uint32_t formId)
    {
        auto* forms = *reinterpret_cast<NiTPointerMap<TESForm>**>(addr::kFormMap);
        return forms ? forms->Lookup(formId) : nullptr;
    }

    TESObjectREFR* LookupRef(uint32_t refId)
    {
        TESForm* form = LookupForm(refId);
        return form && form->GetIsReference() ? static_cast<TESObjectREFR*>(form) : nullptr;
    }

    uint32_t RefId(const TESObjectREFR* ref)
    {
        return ref ? ref->refID : 0;
    }

    // app-culled (NiAVObject +0x30 bit 0): hides the shadow too, unlike alpha 0
    void SetCulled(TESObjectREFR* ref, bool culled)
    {
        NiNode* node = ref ? ref->GetNiNode() : nullptr;
        if (!node)
            return;
        auto& flags = *reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(node) + 0x30);
        flags = culled ? (flags | 1u) : (flags & ~1u);
    }

    bool IsWorldSpace(uint32_t space)
    {
        TESForm* f = space ? LookupForm(space) : nullptr;
        return f && f->typeID == kFormType_TESWorldSpace;
    }

    uintptr_t FacingAddress(uint32_t refId)
    {
        TESObjectREFR* r = LookupRef(refId);
        return r ? reinterpret_cast<uintptr_t>(&r->rotZ) : 0;
    }

    bool GetPose(const TESObjectREFR* ref, coop::Pose& out)
    {
        if (!ref || !ref->parentCell)
            return false;
        const TESObjectCELL* cell = ref->parentCell;
        out.space = cell->worldSpace ? cell->worldSpace->refID : cell->refID;
        out.x = ref->posX;
        out.y = ref->posY;
        out.z = ref->posZ;
        out.heading = ref->rotZ;
        out.pitch = ref->rotX;
        return true;
    }

    namespace
    {
        int StanceBits(TESObjectREFR* ref)
        {
            NVSEArrayVarInterface::Element result;
            if (!g_compiled || !ref || !g_scripts->CallFunction(g_playerFlags, ref, nullptr, &result, 0))
                return 0;
            return static_cast<int>(result.GetNumber());
        }
    }

    // aiming down the sights. Decomp: Actor_GetIronSights 0x008BBC10 (thiscall, bool) and
    // Actor::SetAimingWeapon 0x008BB650 (thiscall: aim, bypass the "already so" check, keep if the weapon can't)
    bool IsAiming(TESObjectREFR* ref)
    {
        if (!IsActor(ref))
            return false;
        return reinterpret_cast<bool(__thiscall*)(TESObjectREFR*)>(0x008BBC10)(ref);
    }

    void SetAiming(TESObjectREFR* ref, bool aim)
    {
        if (!IsActor(ref))
            return;
        reinterpret_cast<void(__thiscall*)(TESObjectREFR*, bool, bool, bool)>(0x008BB650)(ref, aim, false, false);
    }

    // blocking. Decomp: Actor_SetBlock 0x00894CC0 (thiscall, bool) sets the byte at actor + 0xF0
    bool IsBlocking(TESObjectREFR* ref)
    {
        return IsActor(ref) && *(reinterpret_cast<const uint8_t*>(ref) + 0xF0) != 0;
    }

    void SetBlocking(TESObjectREFR* ref, bool block)
    {
        if (IsActor(ref))
            reinterpret_cast<bool(__thiscall*)(TESObjectREFR*, bool)>(0x00894CC0)(ref, block);
    }

    uint8_t StanceFlags(TESObjectREFR* ref)
    {
        return static_cast<uint8_t>(StanceBits(ref)) & coop::Pose::kKnownFlags;
    }

    void Stance(TESObjectREFR* ref, uint8_t& flags, int& sitting)
    {
        int bits = StanceBits(ref);
        flags = static_cast<uint8_t>(bits) & coop::Pose::kKnownFlags;
        sitting = (bits >> 2) & 7;
    }

    void NpcStance(TESObjectREFR* ref, uint8_t& flags, int& furniture)
    {
        Stance(ref, flags, furniture);
        if (!furniture && g_compiled && g_sleepState && IsActor(ref))
            furniture = static_cast<int>(Number(g_sleepState, ref)) & 7;
        coop::Pose me, it;
        if (TESObjectREFR* used = furniture ? nullptr : CurrentSeat(ref); used && GetPose(ref, me) && GetPose(used, it) &&
            me.space == it.space && std::hypot(me.x - it.x, me.y - it.y) < 80.0f)
            furniture = 3;   // any other furniture (leaning, kneeling)
    }

    std::vector<uint32_t> PlayerGear()
    {
        return Gear(Player(), false);
    }

    std::vector<uint32_t> Gear(TESObjectREFR* ref, bool armourOnly)
    {
        std::vector<uint32_t> items;
        if (!g_compiled || !IsActor(ref))
            return items;
        for (int slot = 0; slot < kEquipSlots; ++slot)
        {
            NVSEArrayVarInterface::Element result;
            if (!g_scripts->CallFunction(g_equipped, ref, nullptr, &result, 1, static_cast<uint32_t>(slot)))
                continue;
            TESForm* item = result.GetTESForm();
            if (item && (!armourOnly || item->IsArmor()))
                items.push_back(item->refID);
        }
        return items;
    }

    std::vector<net::WornItem> WornGear(TESObjectREFR* ref)
    {
        std::vector<net::WornItem> items;
        NVSEArrayVarInterface::Element result;
        if (!g_wornGear || !g_arrays || !IsActor(ref) || !g_scripts->CallFunction(g_wornGear, ref, nullptr, &result, 0))
            return items;
        auto* array = result.GetArray();
        uint32_t size = array ? g_arrays->GetArraySize(array) : 0;
        if (!size || size == static_cast<uint32_t>(-1) || size % 2 || size > 2 * kEquipSlots)
            return items;
        std::vector<NVSEArrayVarInterface::Element> elements(size);
        if (!g_arrays->GetElements(array, elements.data(), nullptr))
            return items;
        for (uint32_t i = 0; i < size; i += 2)
        {
            TESForm* item = elements[i].GetTESForm();
            double health = elements[i + 1].GetNumber();
            if (!item || !item->IsArmor() ||
                std::any_of(items.begin(), items.end(), [&](const net::WornItem& o) { return o.item == item->refID; }))
                continue;
            items.push_back({item->refID, health >= 0 && health <= 100 ? static_cast<uint8_t>(health) :
                net::kNoCondition});
        }
        std::sort(items.begin(), items.end(),
            [](const net::WornItem& a, const net::WornItem& b) { return a.item < b.item; });
        return items;
    }

    bool Wear(TESObjectREFR* ref, const net::WornItem& item)
    {
        TESForm* form = LookupForm(item.item);
        if (!g_wearAt || !IsActor(ref) || !form || !form->IsArmor() || RefusedByGate(ref, "Wear"))
            return false;
        uint32_t health = item.health <= 100 ? item.health : 100;
        g_scripts->CallFunctionAlt(g_wearAt, ref, 2, form, health);
        return true;
    }

    bool InDocMitchellsHouse()
    {
        TESObjectREFR* player = Player();
        return player && player->parentCell && player->parentCell->refID == ids::kDocMitchellHouse;
    }

    bool IsPastIntro()
    {
        TESObjectREFR* player = Player();
        if (!player || !player->parentCell || QuestStage(ids::kBennyIntroQuest) >= 0)
            return false;
        TESForm* quest = LookupForm(ids::kIntroQuest);
        bool tutorialDone = quest && quest->typeID == kFormType_TESQuest &&
            (static_cast<TESQuest*>(quest)->flags & layout::kQuestCompleted) != 0;
        return tutorialDone || !InDocMitchellsHouse();
    }

    namespace
    {
        TESObjectREFR* Place(TESForm* base)
        {
            if (!g_compiled || !Player())
                return nullptr;
            NVSEArrayVarInterface::Element result;
            if (!base || !g_scripts->CallFunction(g_spawn, Player(), nullptr, &result, 1, base))
                return nullptr;
            TESForm* form = result.GetTESForm();
            return form && form->GetIsReference() ? static_cast<TESObjectREFR*>(form) : nullptr;
        }
    }

    TESObjectREFR* PlaceActor(uint32_t baseId)
    {
        TESForm* base = LookupForm(baseId);
        if (!base || (base->typeID != kFormType_TESNPC && base->typeID != kFormType_TESCreature &&
            base->typeID != kFormType_TESLevCreature && base->typeID != kFormType_TESLevCharacter))
            return nullptr;
        return Place(base);
    }

        void SetName(String& s, const char* name)
        {
            size_t len = 0;
            while (name[len] && len < 63)
                ++len;
            auto* text = static_cast<char*>(reinterpret_cast<void*(__cdecl*)(UInt32)>(addr::kFormHeapAllocate)(
                static_cast<UInt32>(len + 1)));
            if (!text)
                return;
            for (size_t i = 0; i < len; ++i)
                text[i] = static_cast<unsigned char>(name[i]) < 0x20 ? '?' : name[i];
            text[len] = 0;
            s.m_data = text;
            s.m_dataLen = s.m_bufLen = static_cast<UInt16>(len);
        }

    bool g_noRotateFlag = true;

    namespace
    {
        std::map<uint32_t, std::pair<int, bool>> g_noTurnBases;
        std::set<uint32_t> g_copyRefs;
        bool g_ourWeaponCall = false;   // our own draw or put away (copies' own are refused)
        // copies sit only where and when the host's NPC does
        std::map<uint32_t, uint32_t> g_copySeat;   // copy -> the seat its host's NPC is in (none: not sitting)
        std::map<uint32_t, std::pair<uint32_t, uint8_t>> g_copySpot;   // copy -> the seat and spot we last sat it in
        std::set<uint32_t> g_heldSeated;
        uint32_t g_standingCopy = 0;               // the copy we're getting up right now
        uint32_t g_sitsRefused = 0, g_getUpsRefused = 0;
        std::map<uint32_t, uint32_t> g_sitSteppedAt;   // copy -> when the game last ran its sit itself

        // process sit states (SIT_SLEEP_STATE): 1-3 sitting down, 4 seated, 5 getting up; 6-10 the same for beds
        uint8_t SitState(TESObjectREFR* actor)
        {
            auto* process = static_cast<Actor*>(actor)->baseProcess;
            return process && process->processLevel <= 1 ? reinterpret_cast<uint8_t*>(process)[0x13D] : 0;
        }

        // sitting down and getting up are idle picks too
        bool PicksOwnIdles(TESObjectREFR* actor)
        {
            if (!g_copyRefs.count(actor->refID))
                return true;
            uint8_t sit = SitState(actor);
            return sit != 0 && sit != 4 && sit != 9;
        }

        // seated: its seat's loop
        bool LoadsSeatLoop(TESObjectREFR* actor)
        {
            return !g_copyRefs.count(actor->refID) || SitState(actor) != 0;
        }

        // DetailedActorPathHandler::UpdateRotation (0x9E7D70, called from 0x9E0CCA and 0x9E17B5) turns an actor
        // toward its path target every frame; a copy keeps the heading we give it
        constexpr uintptr_t kPathUpdateRotation = 0x009E7D70;
        constexpr uintptr_t kPathUpdateRotationCalls[] = {0x009E0CCA, 0x009E17B5};
        using PathRotationFn = float(__thiscall*)(void*, float);
        float __fastcall PathRotationHook(void* handler, void*, float dt)
        {
            auto* actor = handler ? *reinterpret_cast<TESObjectREFR**>(static_cast<char*>(handler) + 4) : nullptr;
            if (actor && g_copyRefs.count(actor->refID))
                return actor->rotZ;
            return reinterpret_cast<PathRotationFn>(kPathUpdateRotation)(handler, dt);
        }

        // UpdateMovementState also calls Actor::SetHeading (vtable +0x2C4) at 0x9E0CEF and 0x9E136A, the engine's only
        // other writer of the heading. Those 8 bytes become a call here (+3 nops; ecx the actor, edx its vtable, the
        // heading on the stack, popped as the original does), which leaves a copy's heading alone.
        constexpr uintptr_t kPathSetHeadingSites[] = {0x009E0CEF, 0x009E136A};
        constexpr uint8_t kPathSetHeadingBytes[8] = {0x8B, 0x82, 0xC4, 0x02, 0x00, 0x00, 0xFF, 0xD0};
        using SetHeadingFn = void(__thiscall*)(void*, float);
        void __fastcall PathSetHeadingHook(TESObjectREFR* actor, void** vtable, float heading)
        {
            if (actor && g_copyRefs.count(actor->refID))
                return;
            reinterpret_cast<SetHeadingFn>(vtable[0x2C4 / 4])(actor, heading);
        }

        int PatchSetHeading()
        {
            int patched = 0;
            for (uintptr_t site : kPathSetHeadingSites)
            {
                auto* p = reinterpret_cast<uint8_t*>(site);
                if (std::memcmp(p, kPathSetHeadingBytes, 8) != 0)
                {
                    LOG_WARN("Copies: the path set-heading call at %08X isn't what we expect (%02X %02X %02X); not hooked",
                        static_cast<unsigned>(site), p[0], p[1], p[2]);
                    continue;
                }
                DWORD old = 0;
                if (!VirtualProtect(p, 8, PAGE_EXECUTE_READWRITE, &old))
                    continue;
                int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&PathSetHeadingHook) - (site + 5));
                p[0] = 0xE8;
                std::memcpy(p + 1, &rel, 4);
                p[5] = p[6] = p[7] = 0x90;
                VirtualProtect(p, 8, old, &old);
                FlushInstructionCache(GetCurrentProcess(), p, 8);
                ++patched;
            }
            return patched;
        }

        int PatchCalls(const uintptr_t* sites, size_t count, uintptr_t expect, const void* to, const char* what)
        {
            int patched = 0;
            for (size_t i = 0; i < count; ++i)
            {
                uintptr_t site = sites[i];
                auto* p = reinterpret_cast<uint8_t*>(site);
                int32_t rel = 0;
                std::memcpy(&rel, p + 1, 4);
                if (p[0] != 0xE8 || site + 5 + rel != expect)
                {
                    LOG_WARN("Copies: the %s call at %08X isn't what we expect (%02X, to %08X); not hooked", what,
                        static_cast<unsigned>(site), p[0], static_cast<unsigned>(site + 5 + rel));
                    continue;
                }
                DWORD old = 0;
                if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old))
                    continue;
                int32_t ours = static_cast<int32_t>(reinterpret_cast<uintptr_t>(to) - (site + 5));
                std::memcpy(p + 1, &ours, 4);
                VirtualProtect(p, 5, old, &old);
                FlushInstructionCache(GetCurrentProcess(), p, 5);
                ++patched;
            }
            return patched;
        }
    }

    namespace
    {
        // Actor::InitiateGetUpPackage (0x8A75A0, vtable slot 0x106): a held copy stays down until the host's NPC gets up
        constexpr uintptr_t kGetUp = 0x008A75A0;
        constexpr uintptr_t kGetUpSlots[2] = {0x01086E84, 0x010874C4};
        uintptr_t g_getUpOrig[2] = {};

        template <int I>
        void __fastcall GetUpHook(TESObjectREFR* actor, void*)
        {
            if (actor && g_heldSeated.count(actor->refID) && actor->refID != g_standingCopy)
            {
                ++g_getUpsRefused;
                return;
            }
            reinterpret_cast<void(__thiscall*)(TESObjectREFR*)>(g_getUpOrig[I])(actor);
        }

        // MiddleHighProcess::SitOrSleep (0x009213E0, the MiddleHigh and High process tables): a copy starts sitting
        // only on the seat its host's NPC is in
        constexpr uintptr_t kSitOrSleep = 0x009213E0;
        constexpr uintptr_t kSitOrSleepSlots[2] = {0x01087B14, 0x010892FC};
        uintptr_t g_sitOrSleepOrig[2] = {};

        template <int I>
        bool __fastcall SitOrSleepHook(void* process, void*, TESObjectREFR* actor)
        {
            auto* p = static_cast<uint8_t*>(process);
            if (actor && g_copyRefs.count(actor->refID))
                g_sitSteppedAt[actor->refID] = GetTickCount();
            if (actor && g_copyRefs.count(actor->refID) && p[0x13D] == 0)
            {
                auto* seat = *reinterpret_cast<TESObjectREFR**>(p + 0x140);
                auto it = g_copySeat.find(actor->refID);
                if (!seat || it == g_copySeat.end() || it->second != seat->refID)
                {
                    ++g_sitsRefused;
                    ReleaseSeat(actor);
                    return false;
                }
            }
            return reinterpret_cast<bool(__thiscall*)(void*, TESObjectREFR*)>(g_sitOrSleepOrig[I])(process, actor);
        }

        bool PatchTableSlot(uintptr_t slot, const void* to, uintptr_t& was, uintptr_t expect)
        {
            auto* p = reinterpret_cast<uintptr_t*>(slot);
            if (*p != expect)
                return false;
            DWORD old;
            if (!VirtualProtect(p, 4, PAGE_READWRITE, &old))
                return false;
            was = *p;
            *p = reinterpret_cast<uintptr_t>(to);
            VirtualProtect(p, 4, old, &old);
            return true;
        }

        bool HookCopySeats()
        {
            bool getUp = PatchTableSlot(kGetUpSlots[0], reinterpret_cast<const void*>(&GetUpHook<0>), g_getUpOrig[0], kGetUp);
            getUp = PatchTableSlot(kGetUpSlots[1], reinterpret_cast<const void*>(&GetUpHook<1>), g_getUpOrig[1], kGetUp) &&
                getUp;
            bool sit = PatchTableSlot(kSitOrSleepSlots[0], reinterpret_cast<const void*>(&SitOrSleepHook<0>),
                g_sitOrSleepOrig[0], kSitOrSleep);
            sit = PatchTableSlot(kSitOrSleepSlots[1], reinterpret_cast<const void*>(&SitOrSleepHook<1>),
                g_sitOrSleepOrig[1], kSitOrSleep) && sit;
            LOG_INFO("Copies: %s; %s", getUp ? "stay seated while the host's NPC sits" :
                "may get up on their own (the actor tables aren't as expected)", sit ? "sit only where it sits" :
                "may sit on their own (the process tables aren't as expected)");
            return getUp && sit;
        }
    }

    bool HookCopyTurning()
    {
        static bool s_done = false;
        if (s_done)
            return true;
        HookCopySeats();
        int rotation = PatchCalls(kPathUpdateRotationCalls, 2, kPathUpdateRotation,
            reinterpret_cast<const void*>(&PathRotationHook), "path rotation");
        int heading = PatchSetHeading();
        s_done = true;
        LOG_INFO("Copies: path rotation hooked at %d of 2 calls, its set-heading at %d of 2 (copies turn only as the "
            "host's NPC)", rotation, heading);
        return rotation + heading > 0;
    }
    void SetPuppetTurns(uint32_t refId, bool ours)
    {
        if (!refId)
            return;
        if (ours)
            g_copyRefs.insert(refId);
        else
            g_copyRefs.erase(refId);
    }

    void SetCopyBodyTurns(TESObjectREFR* actor, bool copy)
    {
        TESForm* form = actor ? actor->baseForm : nullptr;
        if (!form || (form->typeID != kFormType_TESNPC && form->typeID != kFormType_TESCreature))
            return;
        if (copy)
            g_copyRefs.insert(actor->refID);
        else
            g_copyRefs.erase(actor->refID);
        auto* base = static_cast<TESActorBase*>(form);
        constexpr uint32_t kNoRotate = 0x40000000;
        auto it = g_noTurnBases.find(form->refID);
        if (copy)
        {
            if (it == g_noTurnBases.end())
                it = g_noTurnBases.emplace(form->refID, std::make_pair(0, (base->baseData.flags & kNoRotate) != 0)).first;
            if (it->second.first++ == 0)
                base->baseData.flags |= kNoRotate;
        }
        else if (it != g_noTurnBases.end() && --it->second.first <= 0)
        {
            if (!it->second.second)
                base->baseData.flags &= ~kNoRotate;
            g_noTurnBases.erase(it);
        }
    }

    void ResetCopyTurns()
    {
        constexpr uint32_t kNoRotate = 0x40000000;
        for (const auto& [baseId, state] : g_noTurnBases)
        {
            TESForm* form = LookupForm(baseId);
            if (!state.second && form && (form->typeID == kFormType_TESNPC || form->typeID == kFormType_TESCreature))
                static_cast<TESActorBase*>(form)->baseData.flags &= ~kNoRotate;
        }
        g_noTurnBases.clear();
        g_copyRefs.clear();
        g_copySeat.clear();
        g_copySpot.clear();
        g_heldSeated.clear();
        g_sitSteppedAt.clear();
    }

    void SetCopySeat(TESObjectREFR* actor, uint32_t seat, bool held)
    {
        if (!actor)
            return;
        if (seat)
            g_copySeat[actor->refID] = seat;
        else
            g_copySeat.erase(actor->refID);
        if (held)
            g_heldSeated.insert(actor->refID);
        else
            g_heldSeated.erase(actor->refID);
    }

    void SeatCounts(uint32_t& sitsRefused, uint32_t& getUpsRefused)
    {
        sitsRefused = g_sitsRefused;
        getUpsRefused = g_getUpsRefused;
        g_sitsRefused = g_getUpsRefused = 0;
    }

    TESObjectREFR* SpawnStandIn(const char* name, const net::PlayerLooks* looks)
    {
        TESForm* original = LookupForm(ids::kStandInBase);
        if (!g_compiled || !Player() || !name || !original || original->typeID != kFormType_TESNPC)
            return nullptr;
        NVSEArrayVarInterface::Element result;
        if (!g_scripts->CallFunction(g_clone, Player(), nullptr, &result, 1, original))
            return nullptr;
        TESForm* copy = result.GetTESForm();
        if (!copy || copy->typeID != kFormType_TESNPC)
            return nullptr;
        auto* base = static_cast<TESActorBase*>(copy);
        SetName(base->fullName.name, name);
        if (g_noRotateFlag)
            base->baseData.flags |= 0x40000000;   // "no rotate to head track" (TESActorBaseData_IsNoRotateToHeadTrack)
        base->container.formCountList.m_listHead.data = nullptr;
        base->container.formCountList.m_listHead.next = nullptr;
        if (g_noTalk)
            base->scriptable.script = g_noTalk;
        else
            LOG_WARN("Friends' characters can be talked to (the no-talking script didn't compile)");
        if (g_standInBases.size() >= kMaxStandInBases)
            g_standInBases.erase(g_standInBases.begin());
        g_standInBases.push_back(copy->refID);
        LOG_DEBUG("Character type %08X for %s", copy->refID, name);
        int shared = 0;
        if (looks && LooksOntoBase(copy, *looks, shared))
            LOG_INFO("Looks: %s's character made looking like them (%s)", name, looks->female ? "female" : "male");
        return Place(copy);
    }

    bool Is3DLoaded(TESObjectREFR* ref)
    {
        return ref && ref->GetNiNode();
    }

    void BringToPlayer(TESObjectREFR* ref)
    {
        MoveOnto(ref, Player());
    }

    namespace
    {
        std::mutex g_movedMx;
        std::map<uint32_t, uint32_t> g_movedAt;
    }

    void MoveOnto(TESObjectREFR* ref, TESObjectREFR* to)
    {
        if (ref)
        {
            std::lock_guard<std::mutex> lock(g_movedMx);
            g_movedAt[RefId(ref)] = GetTickCount();
        }
        if (g_compiled && ref && to)
            g_scripts->CallFunctionAlt(g_bringToPlayer, ref, 1, to);
    }

    void Move(TESObjectREFR* ref, const coop::Pose& pose)
    {
        if (g_compiled && ref)
            g_scripts->CallFunctionAlt(g_move, ref, 4, FloatArg(pose.x), FloatArg(pose.y), FloatArg(pose.z),
                FloatArg(pose.heading * kRadToDeg));
    }

    bool MoveIntoPlace(TESObjectREFR* ref, const coop::Pose& pose)
    {
        TESForm* place = LookupForm(pose.space);
        if (place && place->typeID == kFormType_TESWorldSpace)
        {
            using CellAtFn = TESForm*(__thiscall*)(void*, int, int);
            place = reinterpret_cast<CellAtFn>(layout::kWorldSpaceCellAt)(place,
                static_cast<int>(std::floor(pose.x / 4096.0f)), static_cast<int>(std::floor(pose.y / 4096.0f)));
        }
        if (!g_compiled || !ref || !place || place->typeID != kFormType_TESObjectCELL)
            return false;
        g_scripts->CallFunctionAlt(g_travel, ref, 5, place, FloatArg(pose.x), FloatArg(pose.y), FloatArg(pose.z),
            FloatArg(pose.heading * kRadToDeg));
        return true;
    }

    // set a ref's position directly (no script): what the console's SetPos does. Decomp:
    // TESObjectREFR::SetLocationOnReference 0x00575830 (thiscall, const NiPoint3&) and Script_SetPosBase 0x005C0740
    // (cdecl ref, axis, value: re-reads the position, moves the character controller and the 3D, resets its physics)
    void PlaceAt(TESObjectREFR* ref, float x, float y, float z)
    {
        if (!ref || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z))
            return;
        float p[3] = {x, y, z};
        reinterpret_cast<void(__thiscall*)(TESObjectREFR*, const float*)>(0x00575830)(ref, p);
        reinterpret_cast<void(__cdecl*)(TESObjectREFR*, char, float)>(0x005C0740)(ref, 'Z', z);
    }

    bool TravelTo(const coop::Pose& pose)
    {
        TESForm* place = LookupForm(pose.space);
        if (!g_compiled || !Player() || !place ||
            (place->typeID != kFormType_TESObjectCELL && place->typeID != kFormType_TESWorldSpace))
            return false;
        TESObjectREFR* player = Player();
        if (player->parentCell && player->parentCell->worldSpace && player->parentCell->worldSpace == place)
            g_scripts->CallFunctionAlt(g_moveBy, player, 4, FloatArg(pose.x - player->posX),
                FloatArg(pose.y - player->posY), FloatArg(pose.z - player->posZ), FloatArg(pose.heading * kRadToDeg));
        else
            g_scripts->CallFunctionAlt(g_travel, player, 5, place, FloatArg(pose.x), FloatArg(pose.y),
                FloatArg(pose.z), FloatArg(pose.heading * kRadToDeg));
        return true;
    }

    void Turn(TESObjectREFR* ref, float heading)
    {
        if (g_compiled && ref)
            g_scripts->CallFunctionAlt(g_turn, ref, 1, FloatArg(heading * kRadToDeg));
    }

    namespace
    {
        constexpr uintptr_t kAimSlots = 0x1C4;
        constexpr uintptr_t kAnimSequences = 0xE0;

        void** AimSlots(TESObjectREFR* ref)
        {
            BaseProcess* process = IsActor(ref) ? static_cast<Actor*>(ref)->baseProcess : nullptr;
            if (!process || process->processLevel > 1)
                return nullptr;
            return reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(process) + kAimSlots);
        }

        const char* SequenceName(const void* sequence)
        {
            const char* path = sequence ? *reinterpret_cast<const char* const*>(
                reinterpret_cast<const uint8_t*>(sequence) + 0x08) : nullptr;
            return path ? path : "-";
        }
    }

    void SetPitch(TESObjectREFR* ref, float pitch)
    {
        if (!IsActor(ref) || !std::isfinite(pitch))
            return;
        ref->rotX = pitch;
        void** slots = AimSlots(ref);
        AnimData* anim = slots ? ref->GetAnimData() : nullptr;
        if (!anim)
            return;
        void** playing = reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(anim) + kAnimSequences);
        for (int i = 0; i < 3; ++i)
            if (playing[4 + i])
                slots[i] = playing[4 + i];
    }

    std::map<uint32_t, uint32_t> g_lookFirstSeen, g_lookNextFix;
    std::map<uint32_t, bool> g_headLookOn;
    struct HeadPoint { float p[3]; uint32_t at; };
    std::mutex g_headMx;
    std::map<const void*, HeadPoint> g_headPoints;

    namespace
    {
        std::map<uint32_t, uint32_t> g_ownGroups;
    }

    void ForgetPuppetLooks()
    {
        g_lookFirstSeen.clear();
        g_lookNextFix.clear();
        g_headLookOn.clear();
        g_ownGroups.clear();
        std::lock_guard<std::mutex> lock(g_headMx);
        g_headPoints.clear();
    }

    namespace
    {
        bool Writable(const void* p, size_t size)
        {
            if (!p || reinterpret_cast<uintptr_t>(p) < 0x10000)
                return false;
            MEMORY_BASIC_INFORMATION m;
            if (!VirtualQuery(p, &m, sizeof(m)) || m.State != MEM_COMMIT ||
                !(m.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) || (m.Protect & PAGE_GUARD))
                return false;
            auto end = reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize;
            return reinterpret_cast<uintptr_t>(p) + size <= end;
        }

        bool SequenceArraysOk(uint8_t* seq, uint32_t& n, uint8_t*& items, uint8_t*& tags)
        {
            if (!Writable(seq, 0x30))
                return false;
            n = *reinterpret_cast<uint32_t*>(seq + 0x0C);
            items = *reinterpret_cast<uint8_t**>(seq + 0x14);
            tags = *reinterpret_cast<uint8_t**>(seq + 0x18);
            return n > 0 && n <= 512 && Writable(items, n * 0x10) && Writable(tags, n * 0x14);
        }

        // the crouched aim up/down sequences give the pelvis priority 25 and the level aim 26: raise each bone to the
        // level aim's (NiControllerSequence: interp items +0x14, 0x10 each, priority +0x0D; ID tags +0x18, 0x14 each, name first)
        bool MatchAimPriorities(uint8_t* base, uint8_t* tilt)
        {
            if (!base || !tilt)
                return false;
            uint32_t checkB = 0, checkT = 0;
            uint8_t *ib = nullptr, *tb = nullptr, *it = nullptr, *tt0 = nullptr;
            if (!SequenceArraysOk(base, checkB, ib, tb) || !SequenceArraysOk(tilt, checkT, it, tt0))
                return false;
            uint32_t nb = *reinterpret_cast<uint32_t*>(base + 0x0C), nt = *reinterpret_cast<uint32_t*>(tilt + 0x0C);
            uint8_t* bi = *reinterpret_cast<uint8_t**>(base + 0x14);
            uint8_t* ti = *reinterpret_cast<uint8_t**>(tilt + 0x14);
            uint8_t* bt = *reinterpret_cast<uint8_t**>(base + 0x18);
            uint8_t* tt = *reinterpret_cast<uint8_t**>(tilt + 0x18);
            if (!bi || !ti || !bt || !tt || nb > 512 || nt > 512)
                return false;
            bool changed = false;
            for (uint32_t i = 0; i < nt; ++i)
            {
                const char* bone = *reinterpret_cast<const char* const*>(tt + i * 0x14);
                if (!bone)
                    continue;
                for (uint32_t k = 0; k < nb; ++k)
                    if (*reinterpret_cast<const char* const*>(bt + k * 0x14) == bone)
                    {
                        uint8_t want = bi[k * 0x10 + 0x0D];
                        if (ti[i * 0x10 + 0x0D] < want)
                        {
                            ti[i * 0x10 + 0x0D] = want;
                            changed = true;
                        }
                        break;
                    }
            }
            return changed;
        }
    }

    bool g_headLook = true;

    namespace
    {
        uintptr_t g_lookAtOrig = 0, g_easeOutOrig[4] = {}, g_lookOffOrig[2] = {}, g_adjustOrig = 0;
        // DoLookAtIK 0x00C7AA60 calls AdjustCurrentTarget (0x00C78160) here: it parks the target beside the head when
        // easing out (+0xB2) or when it thinks the target is behind the character (+0x1A4)
        constexpr uintptr_t kAdjustCall = 0x00C7AA8A;
        std::atomic<uint32_t> g_adjustEaseOut{0}, g_adjustBehind{0}, g_adjustCalls{0}, g_adjustDriven{0}, g_adjustPulled{0};
        // Actor_UpdateRagdollAnimState switches the look IK off here for some weapons
        constexpr uintptr_t kLookOffCalls[2] = {0x008BD521, 0x008A3AA6};
        constexpr uintptr_t kLookAtCall = 0x008A3AD1;
        // the look IK's ease-outs: three in HandleHeadTracking 0x8A3100, one in Actor_UpdateRagdollAnimState (0x8BD483)
        constexpr uintptr_t kEaseOutCalls[4] = {0x008A31AF, 0x008A3A93, 0x008A3B25, 0x008BD483};

        bool OurHeadPoint(const void* ctrl, float* out)
        {
            std::lock_guard<std::mutex> lock(g_headMx);
            auto it = g_headPoints.find(ctrl);
            if (it == g_headPoints.end() || GetTickCount() - it->second.at > 1000)
                return false;
            if (out)
                std::memcpy(out, it->second.p, sizeof it->second.p);
            return true;
        }

        void __fastcall LookAtHook(void* ctrl, void*, const float* point, bool activate)
        {
            float ours[3];
            const float* use = OurHeadPoint(ctrl, ours) ? ours : point;
            reinterpret_cast<void(__thiscall*)(void*, const float*, bool)>(g_lookAtOrig)(ctrl, use, activate);
        }

        template <int I>
        void __fastcall EaseOutHook(void* ctrl, void*, bool easeOut)
        {
            if (easeOut && OurHeadPoint(ctrl, nullptr))
                easeOut = false;
            reinterpret_cast<void(__thiscall*)(void*, bool)>(g_easeOutOrig[I])(ctrl, easeOut);
        }

        // MiddleHighProcess_LoadDynamicIdle (0x921120): an actor's own idle pick
        constexpr uintptr_t kLoadIdleSlots[2] = {0x01087D3C, 0x01089524};
        uintptr_t g_loadIdleOrig[2] = {};
        std::atomic<uint32_t> g_idlesRefused{0};

        template <int I>
        bool __fastcall LoadIdleHook(void* process, void*, TESObjectREFR* actor)
        {
            if (actor && (IsStandIn(actor) || !LoadsSeatLoop(actor)))
            {
                ++g_idlesRefused;
                return false;
            }
            return reinterpret_cast<bool(__thiscall*)(void*, TESObjectREFR*)>(g_loadIdleOrig[I])(process, actor);
        }

        // HighProcess::StartIdleAnimation (0x8DAB40, slot 0x010878A8): with no idle given the game picks one
        constexpr uintptr_t kStartIdleSlot = 0x010878A8;
        uintptr_t g_startIdleOrig = 0;

        bool __fastcall StartIdleHook(void* process, void*, TESObjectREFR* actor, void* idle, int playType, int start,
            int force, int check)
        {
            if (!idle && actor && (IsStandIn(actor) || !PicksOwnIdles(actor)))
            {
                ++g_idlesRefused;
                return false;
            }
            return reinterpret_cast<bool(__thiscall*)(void*, TESObjectREFR*, void*, int, int, int, int)>(g_startIdleOrig)(
                process, actor, idle, playType, start, force, check);
        }

        bool PatchSlot(uintptr_t slot, const void* to, uintptr_t& was, uintptr_t expect = 0x00921120)
        {
            auto* p = reinterpret_cast<uintptr_t*>(slot);
            if (*p != expect)
                return false;
            DWORD old;
            if (!VirtualProtect(p, 4, PAGE_READWRITE, &old))
                return false;
            was = *p;
            *p = reinterpret_cast<uintptr_t>(to);
            VirtualProtect(p, 4, old, &old);
            return true;
        }

        void __fastcall AdjustHook(void* ctrl, void*)
        {
            float ours[3];
            uint8_t* c = static_cast<uint8_t*>(ctrl);
            bool driven = OurHeadPoint(ctrl, ours);
            ++g_adjustCalls;
            if (driven)
                ++g_adjustDriven;
            if (driven && c[0xB2])
            {
                c[0xB2] = 0;
                ++g_adjustEaseOut;
            }
            reinterpret_cast<void(__thiscall*)(void*)>(g_adjustOrig)(ctrl);
            if (driven)
            {
                // its last step pulls the target toward the head bone (0x00C785F3): put ours back
                float* t = reinterpret_cast<float*>(c + 0xD0);
                float want[3] = {ours[0] / 7.0f, ours[1] / 7.0f, ours[2] / 7.0f};
                if (c[0x1A4])
                    ++g_adjustBehind;
                else if (std::fabs(t[0] - want[0]) + std::fabs(t[1] - want[1]) + std::fabs(t[2] - want[2]) > 1.0f)
                    ++g_adjustPulled;
                c[0x1A4] = 0;
                t[0] = want[0];
                t[1] = want[1];
                t[2] = want[2];
                t[3] = 0.0f;
            }
        }

        template <int I>
        void __fastcall LookOffHook(void* ctrl, void*, int enabled)
        {
            if (!(enabled & 0xFF) && OurHeadPoint(ctrl, nullptr))
                return;
            reinterpret_cast<void(__thiscall*)(void*, int)>(g_lookOffOrig[I])(ctrl, enabled);
        }

        bool HookHeadTracking()
        {
            static int s_state = 0;
            if (s_state)
                return s_state > 0;
            s_state = -1;
            for (uintptr_t site : kEaseOutCalls)
                if (*reinterpret_cast<const uint8_t*>(site) != 0xE8)
                {
                    LOG_WARN("Head look: %08X isn't a call (another plugin?); stand-ins' heads stay as the game has them",
                        static_cast<unsigned>(site));
                    return false;
                }
            if (*reinterpret_cast<const uint8_t*>(kLookAtCall) != 0xE8 || *reinterpret_cast<const uint8_t*>(kLookOffCalls[0]) != 0xE8 ||
                *reinterpret_cast<const uint8_t*>(kLookOffCalls[1]) != 0xE8 || *reinterpret_cast<const uint8_t*>(kAdjustCall) != 0xE8)
            {
                LOG_WARN("Head look: %08X isn't a call; stand-ins' heads stay as the game has them",
                    static_cast<unsigned>(kLookAtCall));
                return false;
            }
            g_lookAtOrig = HookCall(kLookAtCall, reinterpret_cast<const void*>(&LookAtHook));
            g_easeOutOrig[0] = HookCall(kEaseOutCalls[0], reinterpret_cast<const void*>(&EaseOutHook<0>));
            g_easeOutOrig[1] = HookCall(kEaseOutCalls[1], reinterpret_cast<const void*>(&EaseOutHook<1>));
            g_easeOutOrig[2] = HookCall(kEaseOutCalls[2], reinterpret_cast<const void*>(&EaseOutHook<2>));
            g_easeOutOrig[3] = HookCall(kEaseOutCalls[3], reinterpret_cast<const void*>(&EaseOutHook<3>));
            g_lookOffOrig[0] = HookCall(kLookOffCalls[0], reinterpret_cast<const void*>(&LookOffHook<0>));
            g_lookOffOrig[1] = HookCall(kLookOffCalls[1], reinterpret_cast<const void*>(&LookOffHook<1>));
            g_adjustOrig = HookCall(kAdjustCall, reinterpret_cast<const void*>(&AdjustHook));
            bool idles = PatchSlot(kLoadIdleSlots[0], reinterpret_cast<const void*>(&LoadIdleHook<0>), g_loadIdleOrig[0]);
            idles = PatchSlot(kLoadIdleSlots[1], reinterpret_cast<const void*>(&LoadIdleHook<1>), g_loadIdleOrig[1]) && idles;
            idles = PatchSlot(kStartIdleSlot, reinterpret_cast<const void*>(&StartIdleHook), g_startIdleOrig, 0x008DAB40) && idles;
            LOG_INFO("Idles: other players' characters %s", idles ? "pick no idles of their own" :
                "may still pick idles (the process tables aren't as expected)");
            s_state = 1;
            LOG_INFO("Head look: hooked the game's head tracking (stand-ins look where their players look)");
            return true;
        }
    }

    void HeadLookAt(TESObjectREFR* ref, float pitch, float heading, bool on)
    {
        uint8_t* ctrl = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(ref) + 0xAC);   // Actor::m_pRagdollController
        if (!ctrl || !Writable(ctrl, 0x100))
            return;
        bool& was = g_headLookOn[ref->refID];
        if (!on || !HookHeadTracking())
        {
            if (was)
            {
                {
                    std::lock_guard<std::mutex> lock(g_headMx);
                    g_headPoints.erase(ctrl);
                }
                reinterpret_cast<void(__thiscall*)(void*, int)>(0x00C75580)(ctrl, 0);
                ctrl[0xB1] = 0;
            }
            was = false;
            return;
        }
        float head[3];
        if (!BoneWorldPos(ref, "Bip01 Head", head))
            return;
        constexpr float kAhead = 1000.0f;
        float c = std::cos(pitch);
        float point[3] = {head[0] + kAhead * c * std::sin(heading), head[1] + kAhead * c * std::cos(heading),
            head[2] - kAhead * std::sin(pitch)};
        if (float elbow[3], hand[3]; PlaysSequence(ref, "pipboy") && BoneWorldPos(ref, "Bip01 L Forearm", elbow) &&
            BoneWorldPos(ref, "Bip01 L Hand", hand))
        {
            float d[3];
            for (int i = 0; i < 3; ++i)
                d[i] = elbow[i] + (hand[i] - elbow[i]) * 0.75f - head[i];
            float reach = kAhead / (std::max)(1.0f, std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]));
            for (int i = 0; i < 3; ++i)
                point[i] = head[i] + d[i] * reach;
        }
        {
            std::lock_guard<std::mutex> lock(g_headMx);
            HeadPoint& hp = g_headPoints[ctrl];
            std::memcpy(hp.p, point, sizeof point);
            hp.at = GetTickCount();
        }
        ctrl[0xB1] = 1;
        reinterpret_cast<void(__thiscall*)(void*, const float*, bool)>(0x008A3B70)(ctrl, point, true);
        was = true;
    }

    void PuppetLook(TESObjectREFR* ref, float pitch, float heading, bool weaponOut)
    {
        if (!IsActor(ref) || !std::isfinite(pitch) || !std::isfinite(heading))
            return;
        {
            auto& s_firstSeen = g_lookFirstSeen;
            uint32_t t = GetTickCount();
            auto [it, fresh] = s_firstSeen.emplace(ref->refID, t);
            if (fresh || t - it->second < 3000 || !ref->GetNiNode())
                return;
        }
        // no head-track marker (HighProcess +0x3F8)
        AnimData* anim = ref->GetAnimData();
        if (!anim)
            return;
        uint8_t* a = reinterpret_cast<uint8_t*>(anim);
        auto& s_nextFix = g_lookNextFix;
        uint32_t now = GetTickCount();
        uint32_t& next = s_nextFix[ref->refID];
        if (static_cast<int32_t>(now - next) >= 0)
        {
            next = now + 1000;
            uint8_t* manager = *reinterpret_cast<uint8_t**>(a + process::kAnimController);
            auto* const* sequences = manager ? *reinterpret_cast<uint8_t* const* const*>(manager + process::kControllerSequences) : nullptr;
            uint16_t count = manager ? *reinterpret_cast<const uint16_t*>(manager + process::kControllerSequenceSlots) : 0;
            std::map<std::string, uint8_t*> byName;
            for (uint16_t i = 0; sequences && i < count && i < 1024; ++i)
                if (uint8_t* s = sequences[i])
                {
                    std::string nm = SequenceName(s);
                    for (char& c : nm)
                        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    byName[nm] = s;
                }
            int fixed = 0;
            for (const auto& [nm, s] : byName)
                for (const char* suffix : {"up.kf", "down.kf"})
                {
                    size_t n = std::strlen(suffix);
                    if (nm.size() > n && nm.compare(nm.size() - n, n, suffix) == 0 && nm.find("aim") != std::string::npos)
                    {
                        auto base = byName.find(nm.substr(0, nm.size() - n) + ".kf");
                        if (base != byName.end() && MatchAimPriorities(base->second, s))
                            ++fixed;
                    }
                }
            if (fixed)
                LOG_DEBUG("%08X: %d aim up/down animations given their level aim's priorities", ref->refID, fixed);
        }
        HeadLookAt(ref, pitch, heading, g_headLook && !IsDead(ref) && KnockedState(ref) == 0);
    }

    void LogAimSlots(TESObjectREFR* ref)
    {
        void** slots = AimSlots(ref);
        AnimData* anim = slots ? ref->GetAnimData() : nullptr;
        if (!anim)
        {
            LOG_INFO("Aim slots: no high process or animation data");
            return;
        }
        void** playing = reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(anim) + kAnimSequences);
        auto group = [anim](int layer) {
            return *reinterpret_cast<const uint16_t*>(reinterpret_cast<const uint8_t*>(anim) + process::kAnimGroupIds +
                2 * layer);
        };
        LOG_INFO("Aim slots: tilted %s | %s | %s; playing %s | %s | %s; pitch %.2f; groups %04X (idle layer), %04X %04X "
            "%04X (weapon layers); weapon %s", SequenceName(slots[0]), SequenceName(slots[1]), SequenceName(slots[2]),
            SequenceName(playing[4]), SequenceName(playing[5]), SequenceName(playing[6]), ref->rotX, group(0), group(4),
            group(5), group(6), (StanceFlags(ref) & coop::Pose::kWeaponOut) ? "out" : "away");
    }

    bool PlaysGroup(TESObjectREFR* ref, uint8_t group)
    {
        AnimData* anim = IsActor(ref) ? ref->GetAnimData() : nullptr;
        if (!anim)
            return false;
        const uint8_t* a = reinterpret_cast<const uint8_t*>(anim);
        for (int i = 0; i < process::kAnimLayers; ++i)
        {
            uint16_t g = *reinterpret_cast<const uint16_t*>(a + process::kAnimGroupIds + 2 * i);
            if (g != 0xFFFF && (g & 0xFF) == group && *reinterpret_cast<void* const*>(a + kAnimSequences + 4 * i))
                return true;
        }
        return false;
    }

    // set the playback speed (NiControllerSequence frequency, +0x28) of the layers playing a file with
    // this in its name; true if any
    bool SetSequenceSpeed(TESObjectREFR* ref, const char* part, float speed)
    {
        AnimData* anim = IsActor(ref) ? ref->GetAnimData() : nullptr;
        if (!anim || !part)
            return false;
        uint8_t* a = reinterpret_cast<uint8_t*>(anim);
        bool any = false;
        for (int i = 0; i < process::kAnimLayers; ++i)
        {
            uint8_t* seq = *reinterpret_cast<uint8_t**>(a + kAnimSequences + 4 * i);
            if (!seq)
                continue;
            std::string lower(SequenceName(seq));
            for (char& c : lower)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lower.find(part) != std::string::npos && Writable(seq + 0x28, 4))
            {
                *reinterpret_cast<float*>(seq + 0x28) = speed;
                any = true;
            }
        }
        return any;
    }

    // keep the elapsed time (sequence offset +0x48 + AnimData time +0xD0, what Animation_Update 0x00491180
    // compares with the animation's End key) of the sequences whose file name has `part` at `elapsed`; with `elapsed`
    // below 0, reads it into `elapsed` instead. Returns whether one is playing.
    bool HoldSequenceElapsed(TESObjectREFR* ref, const char* part, float& elapsed)
    {
        AnimData* anim = IsActor(ref) ? ref->GetAnimData() : nullptr;
        if (!anim || !part)
            return false;
        uint8_t* a = reinterpret_cast<uint8_t*>(anim);
        if (!Writable(a + 0xD0, 4))
            return false;
        float animTime = *reinterpret_cast<float*>(a + 0xD0);
        bool any = false;
        for (int i = 0; i < process::kAnimLayers; ++i)
        {
            uint8_t* seq = *reinterpret_cast<uint8_t**>(a + kAnimSequences + 4 * i);
            if (!seq)
                continue;
            std::string lower(SequenceName(seq));
            for (char& c : lower)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lower.find(part) == std::string::npos || !Writable(seq + 0x48, 4))
                continue;
            float& offset = *reinterpret_cast<float*>(seq + 0x48);
            if (offset < -1.0e30f)
                continue;
            if (elapsed < 0)
                elapsed = offset + animTime;
            else
                offset = elapsed - animTime;
            any = true;
        }
        return any;
    }

    int RaiseSequencePriority(TESObjectREFR* ref, const char* part, uint8_t priority)
    {
        AnimData* anim = IsActor(ref) ? ref->GetAnimData() : nullptr;
        if (!anim || !part)
            return 0;
        uint8_t* a = reinterpret_cast<uint8_t*>(anim);
        int raised = 0;
        for (int i = 0; i < process::kAnimLayers; ++i)
        {
            uint8_t* seq = *reinterpret_cast<uint8_t**>(a + kAnimSequences + 4 * i);
            if (!seq)
                continue;
            std::string lower(SequenceName(seq));
            for (char& c : lower)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lower.find(part) == std::string::npos)
                continue;
            uint32_t n = 0;
            uint8_t *items = nullptr, *tags = nullptr;
            if (!SequenceArraysOk(seq, n, items, tags))
                continue;
            for (uint32_t k = 0; items && k < n && k < 512; ++k)
                if (items[k * 0x10 + 0x0D] < priority)
                {
                    items[k * 0x10 + 0x0D] = priority;
                    ++raised;
                }
        }
        return raised;
    }

    uint32_t g_pipFreezeMs = 1100;

    bool PlaysSequence(TESObjectREFR* ref, const char* part)
    {
        AnimData* anim = IsActor(ref) ? ref->GetAnimData() : nullptr;
        if (!anim || !part)
            return false;
        const uint8_t* a = reinterpret_cast<const uint8_t*>(anim);
        for (int i = 0; i < process::kAnimLayers; ++i)
        {
            const char* name = SequenceName(*reinterpret_cast<void* const*>(a + kAnimSequences + 4 * i));
            std::string lower(name);
            for (char& c : lower)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lower.find(part) != std::string::npos)
                return true;
        }
        return false;
    }

    uint8_t CrippledLimbs(TESObjectREFR* ref)
    {
        static Script* s_script = nullptr;
        if (!s_script)
            s_script = Compile("crippled limbs",
                "float fBits\n"
                "Begin Function {}\n"
                "  set fBits to 0\n"
                "  if GetActorValue PerceptionCondition <= 0\n    set fBits to fBits + 1\n  endif\n"
                "  if GetActorValue EnduranceCondition <= 0\n    set fBits to fBits + 2\n  endif\n"
                "  if GetActorValue LeftAttackCondition <= 0\n    set fBits to fBits + 4\n  endif\n"
                "  if GetActorValue RightAttackCondition <= 0\n    set fBits to fBits + 8\n  endif\n"
                "  if GetActorValue LeftMobilityCondition <= 0\n    set fBits to fBits + 16\n  endif\n"
                "  if GetActorValue RightMobilityCondition <= 0\n    set fBits to fBits + 32\n  endif\n"
                "  if GetActorValue BrainCondition <= 0\n    set fBits to fBits + 64\n  endif\n"
                "  SetFunctionValue fBits\n"
                "End\n");
        if (!s_script || !ref)
            return 0;
        float v = Number(s_script, ref);
        return v >= 0 && v < 128 ? static_cast<uint8_t>(v) : 0;
    }

    void SetCrippledLimbs(TESObjectREFR* ref, uint8_t bits)
    {
        static Script* s_script = nullptr;
        if (!s_script)
        {
            std::string src = "float f0\nfloat f1\nfloat f2\nfloat f3\nfloat f4\nfloat f5\nfloat f6\n"
                "Begin Function {f0 f1 f2 f3 f4 f5 f6}\n";
            const char* avs[7] = {"PerceptionCondition", "EnduranceCondition", "LeftAttackCondition",
                "RightAttackCondition", "LeftMobilityCondition", "RightMobilityCondition", "BrainCondition"};
            for (int i = 0; i < 7; ++i)
            {
                std::string f = "f" + std::to_string(i), av = avs[i];
                src += "  if " + f + " > 0\n    if GetActorValue " + av + " > 0\n      DamageActorValue " + av +
                    " 1000\n    endif\n  elseif GetActorValue " + av + " < 100\n    RestoreActorValue " + av +
                    " 1000\n  endif\n";
            }
            src += "End\n";
            s_script = Compile("set crippled limbs", src.c_str());
        }
        if (!g_compiled || !s_script || !ref)
            return;
        auto bit = [bits](int i) { return FloatArg((bits >> i) & 1 ? 1.0f : 0.0f); };
        g_scripts->CallFunctionAlt(s_script, ref, 7, bit(0), bit(1), bit(2), bit(3), bit(4), bit(5), bit(6));
    }

    bool MakeAnimalsFriendly()
    {
        static Script* s_script = nullptr;
        if (!s_script)
            s_script = Compile("animal friends", "Begin Function {}\n  SetAlly AnimalFriendFaction PlayerFaction 1 1\nEnd\n");
        if (!g_compiled || !s_script || !Player())
            return false;
        g_scripts->CallFunctionAlt(s_script, Player(), 0);
        return true;
    }

    bool HasInventoryChanges(TESObjectREFR* ref)
    {
        return ref && ref->extraDataList.GetByType(0x15) != nullptr;
    }

    // stock a container from its base the game's own way (TESObjectREFR::ResetInventory 0x00574920)
    void StockContainer(TESObjectREFR* ref)
    {
        if (ref)
            reinterpret_cast<void(__thiscall*)(TESObjectREFR*, bool)>(0x00574920)(ref, false);
    }

    // the player's camera (PlayerCharacter_SetFirstPerson 0x00950110; bThirdPerson at +0x64C)
    bool IsThirdPerson()
    {
        return Player() && *(reinterpret_cast<const uint8_t*>(Player()) + 0x64C) != 0;
    }

    void SetFirstPerson(bool first)
    {
        if (Player())
            reinterpret_cast<bool(__thiscall*)(TESObjectREFR*, bool)>(0x00950110)(Player(), first);
    }

    namespace
    {
        bool g_dragging = false;
        bool g_dragAlwaysRun = false;
        std::vector<int> g_dragControlsOff;
    }

    bool* PlayerAlwaysRun()
    {
        TESObjectREFR* player = Player();
        return player ? reinterpret_cast<bool*>(reinterpret_cast<uint8_t*>(player) + layout::kPlayerAlwaysRun) : nullptr;
    }

    void SetDragging(bool on)
    {
        TESObjectREFR* player = Player();
        bool* alwaysRun = PlayerAlwaysRun();
        if (on == g_dragging || !player || !alwaysRun || !g_controlDisabled || !g_disableControl)
            return;
        g_dragging = on;
        if (on)
        {
            SetWeaponOut(player, false);
            for (int control : {layout::kControlAttack, layout::kControlAimBlock, layout::kControlReadyItem,
                     layout::kControlRun, layout::kControlAlwaysRun, layout::kControlJump, layout::kControlVats})
            {
                NVSEArrayVarInterface::Element result;
                if (g_scripts->CallFunction(g_controlDisabled, player, nullptr, &result, 1, static_cast<uint32_t>(control)) &&
                    result.GetNumber() == 0)
                {
                    g_scripts->CallFunction(g_disableControl, player, nullptr, nullptr, 2, static_cast<uint32_t>(control), 1u);
                    g_dragControlsOff.push_back(control);
                }
            }
            g_dragAlwaysRun = *alwaysRun;
            *alwaysRun = false;
        }
        else
        {
            for (int control : g_dragControlsOff)
                g_scripts->CallFunction(g_disableControl, player, nullptr, nullptr, 2, static_cast<uint32_t>(control), 0u);
            g_dragControlsOff.clear();
            *alwaysRun = g_dragAlwaysRun;
        }
        LOG_INFO("Dragging: %s (always-run %s)", on ? "walking only, no weapon" : "back to normal",
            on ? (g_dragAlwaysRun ? "was on: off till we let go" : "was off") : (*alwaysRun ? "on again" : "off"));
    }

    void SetWeaponOut(TESObjectREFR* ref, bool out)
    {
        if (!IsActor(ref))
            return;
        g_ourWeaponCall = true;
        reinterpret_cast<void(__thiscall*)(TESObjectREFR*, bool)>(addr::kActorSetWeaponOut)(ref, out);
        g_ourWeaponCall = false;
    }

    bool Jump(TESObjectREFR* ref)
    {
        if (!IsActor(ref) || !static_cast<Actor*>(ref)->baseProcess)
            return false;
        return reinterpret_cast<int(__thiscall*)(TESObjectREFR*)>(addr::kMobileObjectJump)(ref) != 0;
    }

    void SetAlert(TESObjectREFR* ref, bool alert)
    {
        if (g_alert && IsActor(ref))
            g_scripts->CallFunctionAlt(g_alert, ref, 1, static_cast<uint32_t>(alert ? 1 : 0));
    }

    void SetRestrained(TESObjectREFR* ref, bool on)
    {
        if (g_restrain && IsActor(ref))
            g_scripts->CallFunctionAlt(g_restrain, ref, 1, static_cast<uint32_t>(on ? 1 : 0));
    }

    void SetCombatOff(TESObjectREFR* ref, bool off)
    {
        if (g_combatOff && IsActor(ref))
            g_scripts->CallFunctionAlt(g_combatOff, ref, 1, static_cast<uint32_t>(off ? 1 : 0));
    }

    void EvaluatePackage(TESObjectREFR* ref)
    {
        if (g_evaluate && IsActor(ref))
            g_scripts->CallFunctionAlt(g_evaluate, ref, 0);
    }

    uint16_t MovementFlags(TESObjectREFR* ref)
    {
        return static_cast<uint16_t>(ReadMover(ref).flags);
    }

    void SetMovementFlags(TESObjectREFR* ref, uint16_t flags)
    {
        AskMovementFlags(ref, flags);
    }

    void RemoveAllItems(TESObjectREFR* ref)
    {
        if (g_compiled && ref && !RefusedByGate(ref, "RemoveAllItems"))
            g_scripts->CallFunctionAlt(g_removeAllItems, ref, 0);
    }

    namespace
    {
        TESForm* TempClone(TESForm* form)
        {
            NVSEArrayVarInterface::Element result;
            if (!g_clone || !form || !g_scripts->CallFunction(g_clone, Player(), nullptr, &result, 1, form))
                return nullptr;
            return result.GetTESForm();
        }

        BGSExplosion* HarmlessExplosion(BGSExplosion* explosion, bool quiet = false)
        {
            if (!explosion)
                return nullptr;
            auto& made = quiet ? g_quietExplosions : g_harmlessExplosions;
            if (auto it = made.find(explosion->refID); it != made.end())
                return it->second;
            TESForm* copy = TempClone(explosion);
            if (!copy || copy->typeID != kFormType_BGSExplosion)
                return nullptr;
            auto* e = static_cast<BGSExplosion*>(copy);
            e->damage = 0;
            e->force = 0;
            e->RADlevel = 0;
            e->RADradius = 0;
            e->dissipationTime = 0;
            e->placedObj = nullptr;
            e->enchantable.enchantItem = nullptr;
            e->SetFlag(BGSExplosion::kFlags_KnockDownAlways, false);
            e->SetFlag(BGSExplosion::kFlags_KnockDownByFormula, false);
            if (quiet)
            {
                e->model.SetModelPath(const_cast<char*>(""));
                e->light = nullptr;
                e->sound1 = nullptr;
                e->sound2 = nullptr;
                e->impactDataSet = nullptr;
                e->imageSpaceModForm.unk04 = 0;
                e->ISradius = 0;
            }
            made[explosion->refID] = e;
            return e;
        }

        BGSProjectile* HarmlessProjectile(BGSProjectile* projectile)
        {
            if (!projectile)
                return nullptr;
            if (auto it = g_harmlessProjectiles.find(projectile->refID); it != g_harmlessProjectiles.end())
                return it->second;
            BGSExplosion* explosion = nullptr;
            if (projectile->explosionForm && !(explosion = HarmlessExplosion(projectile->explosionForm, true)))
                return nullptr;
            TESForm* copy = TempClone(projectile);
            if (!copy || copy->typeID != kFormType_BGSProjectile)
                return nullptr;
            auto* p = static_cast<BGSProjectile*>(copy);
            p->explosionForm = explosion;
            p->impactForce = 0;
            p->SetFlag(BGSProjectile::kFlags_CanBePicked, false);
            p->SetFlag(BGSProjectile::kFlags_CanBeDisabled, false);
            g_harmlessProjectiles[projectile->refID] = p;
            LOG_DEBUG("Harmless copy %08X of projectile %08X (explosion %08X)", p->refID, projectile->refID,
                explosion ? explosion->refID : 0);
            return p;
        }

        bool IsHarmlessProjectile(const BGSProjectile* projectile)
        {
            for (auto& [original, copy] : g_harmlessProjectiles)
                if (copy == projectile)
                    return true;
            return false;
        }

        uint32_t HarmlessOriginalOf(uint32_t copyId)
        {
            for (auto& [original, copy] : g_harmless)
                if (copy && copy->refID == copyId)
                    return original;
            return 0;
        }

        TESForm* HarmlessCopy(TESForm* weapon)
        {
            auto it = g_harmless.find(weapon->refID);
            if (it != g_harmless.end())
                return it->second;
            for (auto& [original, copy] : g_harmless)
                if (copy == weapon)
                    return copy;
            NVSEArrayVarInterface::Element result;
            if (g_harmless.size() >= kMaxHarmless ||
                !g_scripts->CallFunction(g_clone, Player(), nullptr, &result, 1, weapon))
                return nullptr;
            TESForm* copy = result.GetTESForm();
            if (!copy || !copy->IsWeapon())
                return nullptr;
            auto* w = static_cast<TESObjectWEAP*>(copy);
            w->attackDmg.damage = 0;
            w->criticalDamage = 0;
            w->criticalPercent = 0;
            w->criticalEffect = nullptr;
            w->enchantable.enchantItem = nullptr;
            w->limbDamageMult = 0;
            if (w->projectile)
            {
                BGSProjectile* harmless = HarmlessProjectile(w->projectile);
                if (harmless)
                    w->projectile = harmless;
                else
                    LOG_WARN("No harmless copy of %08X's projectile %08X: its shots won't be shown", weapon->refID,
                        w->projectile->refID);
            }
            g_harmless[weapon->refID] = copy;
            LOG_DEBUG("Harmless copy %08X of weapon %08X", copy->refID, weapon->refID);
            return copy;
        }

        bool IsGun(const TESObjectWEAP* w)
        {
            return w->eWeaponType >= TESObjectWEAP::kWeapType_OneHandPistol &&
                w->eWeaponType <= TESObjectWEAP::kWeapType_TwoHandLauncher;
        }

        bool IsThrown(const TESObjectWEAP* w)
        {
            return w->eWeaponType >= TESObjectWEAP::kWeapType_OneHandGrenade &&
                w->eWeaponType <= TESObjectWEAP::kWeapType_OneHandThrown;
        }

        bool IsMine(const TESObjectWEAP* w)
        {
            return w->eWeaponType == TESObjectWEAP::kWeapType_OneHandMine ||
                w->eWeaponType == TESObjectWEAP::kWeapType_OneHandLunchboxMine;
        }

        bool CanFire(const TESObjectWEAP* weapon)
        {
            return weapon && g_fire && weapon->projectile && IsHarmlessProjectile(weapon->projectile);
        }

        int CurrentAction(TESObjectREFR* ref)
        {
            BaseProcess* process = IsActor(ref) ? static_cast<Actor*>(ref)->baseProcess : nullptr;
            if (!process || process->processLevel != 0)
                return -1;
            return static_cast<HighProcess*>(process)->currentAction;
        }

        TESObjectWEAP* HeldWeapon(TESObjectREFR* ref)
        {
            NVSEArrayVarInterface::Element result;
            TESForm* held = g_scripts->CallFunction(g_equipped, ref, nullptr, &result, 1, static_cast<uint32_t>(5)) ?
                result.GetTESForm() : nullptr;
            return held && held->IsWeapon() ? static_cast<TESObjectWEAP*>(held) : nullptr;
        }

        bool WeaponLayerPlays(TESObjectREFR* ref)
        {
            AnimData* anim = IsActor(ref) ? ref->GetAnimData() : nullptr;
            if (!anim)
                return false;
            auto* playing = reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(anim) +
                process::kAnimSequences);
            return playing[process::kWeaponLayer] != nullptr;
        }

        void PlayVersions(TESObjectREFR* ref, const std::array<Script*, coop::kAttackVersions>& anims)
        {
            int left = coop::PlayAttackVersions(
                [&](int version) {
                    if (anims[version])
                        g_scripts->CallFunctionAlt(anims[version], ref, 0);
                },
                [&] { return WeaponLayerPlays(ref); });
            if (left)
                LOG_DEBUG("%08X's attack: nothing in its weapon layer, so %d of its up and down versions left out",
                    ref->refID, left);
        }

        void PlayAttackWith(TESObjectREFR* ref, TESObjectWEAP* weapon, uint8_t shots)
        {
            if (weapon && IsThrown(weapon))
            {
                const auto& anims = IsMine(weapon) ? g_mineAnim : g_throwAnim;
                PlayVersions(ref, anims[0] ? anims : g_attackAnim);
                return;
            }
            bool aimed = weapon && IsGun(weapon) && g_attackAnimAimed[0] && IsAiming(ref);
            PlayVersions(ref, aimed ? g_attackAnimAimed : g_attackAnim);
            if (!weapon || !IsGun(weapon) || !CanFire(weapon))
                return;
            for (uint8_t i = 0; i < shots; ++i)
                g_scripts->CallFunctionAlt(g_fire, ref, 1, weapon);
        }

        void ReleaseWith(TESObjectREFR* ref, TESObjectWEAP* weapon)
        {
            if (weapon && IsThrown(weapon) && CanFire(weapon))
                g_scripts->CallFunctionAlt(g_fire, ref, 1, weapon);
        }
    }

    bool EquipOwnWeaponAfterCopy(TESObjectREFR* actor, uint32_t copyId)
    {
        uint32_t original = HarmlessOriginalOf(copyId);
        TESForm* weapon = original ? LookupForm(original) : nullptr;
        if (!actor || !weapon || ItemCount(actor, weapon) <= 0 || !g_pcEquip)
            return false;
        g_scripts->CallFunctionAlt(g_pcEquip, actor, 3, weapon, 0u, 1u);
        return true;
    }

    bool EquipWeaponOnBody(TESObjectREFR* body, uint32_t weaponId)
    {
        TESForm* weapon = weaponId ? LookupForm(weaponId) : nullptr;
        if (!body || !weapon || !weapon->IsWeapon() || !g_pcEquip || ItemCount(body, weapon) <= 0)
            return false;
        TESObjectWEAP* held = HeldWeapon(body);
        if (held == weapon)
            return false;
        g_scripts->CallFunctionAlt(g_pcEquip, body, 3, weapon, 0u, 1u);
        return true;
    }

    bool AddAndEquip(TESObjectREFR* ref, uint32_t formId, coop::GivenRounds* given)
    {
        TESForm* item = LookupForm(formId);
        if (!g_compiled || !ref || !item || !(item->IsArmor() || item->IsWeapon()) || RefusedByGate(ref, "AddAndEquip"))
            return false;
        if (item->IsWeapon() && !(item = HarmlessCopy(item)))
            return false;
        g_scripts->CallFunctionAlt(g_addAndEquip, ref, 1, item);
        if (item->IsWeapon() && IsGun(static_cast<TESObjectWEAP*>(item)) && g_addItems)
        {
            TESForm* ammo = static_cast<TESObjectWEAP*>(item)->ammo.ammo;
            if (ammo && ammo->typeID == kFormType_BGSListForm)
                ammo = static_cast<BGSListForm*>(ammo)->GetNthForm(0);
            if (ammo && ammo->typeID == kFormType_TESAmmo)
            {
                g_scripts->CallFunctionAlt(g_addItems, ref, 2, ammo, static_cast<uint32_t>(kPuppetAmmo));
                if (given)
                    given->Add(ammo->refID, kPuppetAmmo);
            }
        }
        return true;
    }

    void RemoveItem(TESObjectREFR* ref, uint32_t formId)
    {
        TESForm* item = LookupForm(formId);
        if (item && item->IsWeapon())
        {
            auto it = g_harmless.find(formId);
            item = it == g_harmless.end() ? nullptr : it->second;
        }
        if (g_compiled && ref && item && !RefusedByGate(ref, "RemoveItem"))
            g_scripts->CallFunctionAlt(g_removeItem, ref, 1, item);
    }

    MyAttack TakeMyAttacks()
    {
        TESObjectREFR* player = Player();
        if (!g_compiled || !g_rounds || !player)
            return {};
        NVSEArrayVarInterface::Element result;
        TESForm* held = g_scripts->CallFunction(g_equipped, player, nullptr, &result, 1, static_cast<uint32_t>(5)) ?
            result.GetTESForm() : nullptr;
        auto* weapon = held && held->IsWeapon() ? static_cast<TESObjectWEAP*>(held) : nullptr;
        uint32_t weaponId = weapon ? weapon->refID : 0;
        int shots = 0;
        bool gun = weapon && IsGun(weapon);
        bool reloadStarted = false;
        int action = CurrentAction(player);
        bool attackStarted = action == HighProcess::kAnimAction_Attack && g_myAction != HighProcess::kAnimAction_Attack;
        if (gun)
        {
            int rounds = static_cast<int>(Number(g_rounds, player));
            uint32_t gone = 0;
            if (weaponId == g_myWeapon && g_myRounds > rounds)
            {
                int perShot = weapon->ammoUse > 1 ? weapon->ammoUse : 1;
                gone = static_cast<uint32_t>((g_myRounds - rounds + perShot - 1) / perShot);
            }
            g_myRounds = rounds;
            reloadStarted = IsReloadAction(action) && !IsReloadAction(g_myAction);
            shots = static_cast<int>(g_myShots.Look(attackStarted, IsAttackPhase(action), gone, reloadStarted));
        }
        else
        {
            g_myRounds = -1;
            bool thrown = weapon && IsThrown(weapon);
            if (thrown ? IsAttackPhase(action) && !IsAttackPhase(g_myAction) : attackStarted)
                shots = 1;
        }
        bool release = weapon && IsThrown(weapon) && IsThrowRelease(action) && !IsThrowRelease(g_myAction);
        g_myWeapon = weaponId;
        g_myAction = action;
        if (shots > 0)
            LOG_DEBUG("We attacked: %d %s with %08X", shots, gun ? "shots" : "swing", weaponId);
        if (release)
            LOG_DEBUG("Our throw left our hand (%08X)", weaponId);
        if (reloadStarted)
            LOG_DEBUG("We started reloading %08X (%d rounds in it now)", weaponId, g_myRounds);
        return {static_cast<uint8_t>(shots < 255 ? shots : 255), release, reloadStarted};
    }

    void PlayAttack(TESObjectREFR* ref, const std::vector<uint32_t>& worn, uint8_t shots)
    {
        if (!g_compiled || !g_attackAnim[0] || !ref)
            return;
        TESObjectWEAP* weapon = nullptr;
        for (uint32_t id : worn)
            if (auto it = g_harmless.find(id); it != g_harmless.end())
                weapon = static_cast<TESObjectWEAP*>(it->second);
        PlayAttackWith(ref, weapon, shots);
    }

    void PlayNpcAttack(TESObjectREFR* ref, uint8_t shots)
    {
        if (!g_compiled || !g_attackAnim[0] || !ref)
            return;
        TESObjectWEAP* held = HeldWeapon(ref);
        PlayAttackWith(ref, held ? static_cast<TESObjectWEAP*>(HarmlessCopy(held)) : nullptr, shots);
    }

    void ReleaseThrow(TESObjectREFR* ref, const std::vector<uint32_t>& worn)
    {
        if (!g_compiled || !ref)
            return;
        TESObjectWEAP* weapon = nullptr;
        for (uint32_t id : worn)
            if (auto it = g_harmless.find(id); it != g_harmless.end())
                weapon = static_cast<TESObjectWEAP*>(it->second);
        ReleaseWith(ref, weapon);
    }

    void ReleaseNpcThrow(TESObjectREFR* ref)
    {
        if (!g_compiled || !ref)
            return;
        TESObjectWEAP* held = HeldWeapon(ref);
        ReleaseWith(ref, held ? static_cast<TESObjectWEAP*>(HarmlessCopy(held)) : nullptr);
    }

    uint32_t HeldWeaponId(TESObjectREFR* ref)
    {
        TESObjectWEAP* held = g_compiled && ref ? HeldWeapon(ref) : nullptr;
        if (!held)
            return 0;
        for (auto& [original, copy] : g_harmless)
            if (copy == held)
                return original;
        return held->refID;
    }

    bool HoldsHarmless(TESObjectREFR* ref)
    {
        TESObjectWEAP* held = g_compiled && ref ? HeldWeapon(ref) : nullptr;
        for (auto& [original, copy] : g_harmless)
            if (held && copy == held)
                return true;
        return false;
    }

    int CountShots(TESObjectREFR* ref, GunState& state)
    {
        TESObjectWEAP* held = g_compiled && ref ? HeldWeapon(ref) : nullptr;
        uint32_t id = held ? held->refID : 0;
        for (auto& [original, copy] : g_harmless)
            if (held && copy == held)
                id = original;
        bool switched = id != state.weapon;
        state.weapon = id;
        if (!held || !IsGun(held) || !g_npcRounds)
        {
            state.rounds = -1;
            return -1;
        }
        int rounds = static_cast<int>(Number(g_npcRounds, ref));
        int shots = 0;
        if (!switched && state.rounds >= 0 && rounds < state.rounds)
        {
            int perShot = held->ammoUse > 1 ? held->ammoUse : 1;
            shots = (state.rounds - rounds + perShot - 1) / perShot;
        }
        state.rounds = rounds;
        return shots;
    }

    void StopIdle(TESObjectREFR* ref)
    {
        if (g_compiled && g_stopIdle && ref)
            g_scripts->CallFunctionAlt(g_stopIdle, ref, 0);
    }

    namespace
    {
        uint8_t* g_loadSave = nullptr;
        bool (*g_mayLoad)(const std::string&) = nullptr;

        bool __fastcall LoadSaveHook(void* manager, void*, const char* name, uint32_t a, uint32_t b, uint32_t c)
        {
            if (g_mayLoad && name)
            {
                std::string save(name);
                size_t slash = save.find_last_of("\\/");
                if (slash != std::string::npos)
                    save.erase(0, slash + 1);
                if (save.size() > 4 && _stricmp(save.c_str() + save.size() - 4, ".fos") == 0)
                    save.resize(save.size() - 4);
                if (!g_mayLoad(save))
                    return false;
            }
            using Fn = bool(__thiscall*)(void*, const char*, uint32_t, uint32_t, uint32_t);
            return reinterpret_cast<Fn>(g_loadSave)(manager, name, a, b, c);
        }
    }

    bool InstallLoadCheck(bool (*mayLoad)(const std::string& save))
    {
        g_mayLoad = mayLoad;
        if (!g_loadSave)
        {
            static const uint8_t kStart[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x2C, 0x02, 0x00, 0x00};
            g_loadSave = HookStart(addr::kLoadSave, kStart, sizeof(kStart), reinterpret_cast<const void*>(&LoadSaveHook));
        }
        return g_loadSave != nullptr;
    }

    void NoteMadeCharacters(const std::vector<uint32_t>& refIds)
    {
        if (!g_compiled || !g_madeClear || !g_madeAdd || !Player())
            return;
        g_scripts->CallFunctionAlt(g_madeClear, Player(), 0);
        for (uint32_t id : refIds)
            if (TESObjectREFR* ref = LookupRef(id))
                g_scripts->CallFunctionAlt(g_madeAdd, Player(), 1, ref);
    }

    std::vector<uint32_t> SavedMadeCharacters()
    {
        std::vector<uint32_t> ids;
        if (!g_compiled || !g_madeCount || !g_madeGet || !Player())
            return ids;
        int count = static_cast<int>(Number(g_madeCount, Player()));
        constexpr int kMaxSaved = 128;
        for (int i = 0; i < count && i < kMaxSaved; ++i)
        {
            NVSEArrayVarInterface::Element result;
            if (!g_scripts->CallFunction(g_madeGet, Player(), nullptr, &result, 1, static_cast<uint32_t>(i)))
                continue;
            TESForm* form = result.GetTESForm();
            if (form && form->GetIsReference() && (form->refID >> 24) == 0xFF)
                ids.push_back(form->refID);
        }
        return ids;
    }

    void ResetAnimation(TESObjectREFR* ref, int how)
    {
        if (!g_compiled || !IsActor(ref))
            return;
        if (how == 1)
            StopIdle(ref);
        else if (how == 2 && g_idleGroup)
            g_scripts->CallFunctionAlt(g_idleGroup, ref, 0);
        else if (how == 3 && g_forceStopIdle)
            g_scripts->CallFunctionAlt(g_forceStopIdle, ref, 0);
    }

    void Resurrect(TESObjectREFR* ref)
    {
        if (g_compiled && g_resurrect && ref && !RefusedByGate(ref, "Resurrect"))
            g_scripts->CallFunctionAlt(g_resurrect, ref, 0);
    }

    uintptr_t ReloadFunction(TESObjectREFR* ref)
    {
        if (!IsActor(ref))
            return 0;
        return (*reinterpret_cast<uintptr_t* const*>(ref))[addr::kActorReloadSlot];
    }

    bool Reload(TESObjectREFR* ref, int animType)
    {
        TESObjectWEAP* weapon = g_compiled && IsActor(ref) ? HeldWeapon(ref) : nullptr;
        uintptr_t function = ReloadFunction(ref);
        if (!weapon || function != addr::kActorReload)
            return false;
        using ReloadFn = int(__thiscall*)(TESObjectREFR*, TESObjectWEAP*, uint32_t, uint8_t);
        reinterpret_cast<ReloadFn>(function)(ref, weapon, static_cast<uint32_t>(animType), 0);
        return true;
    }

    bool InScriptAnimation(TESObjectREFR* ref)
    {
        return CurrentAction(ref) == HighProcess::kAnimAction_Force_Script_Anim;
    }

    bool IsAttackAction(int action)
    {
        return action == HighProcess::kAnimAction_Attack;
    }

    bool IsAttackPhase(int action)
    {
        return action >= HighProcess::kAnimAction_Attack && action <= HighProcess::kAnimAction_Attack_Throw_Release;
    }

    DWORD g_mainThread = 0;
    void NoteThread(const char* hook, std::atomic<int>& said)
    {
        bool main = GetCurrentThreadId() == g_mainThread;
        int which = main ? 1 : 2;
        if (!g_mainThread || (said.fetch_or(which) & which))
            return;
        if (main)
            LOG_DEBUG("%s runs on the game's main thread", hook);
        else
            LOG_WARN("%s ran on another thread than the game's main one", hook);
    }

    namespace
    {
        uintptr_t g_explosionInit = 0;
        std::vector<SeenExplosion> g_explosions;
        std::mutex g_explosionsLock;

        bool IsOurHarmless(const TESForm* form)
        {
            for (auto* list : {&g_harmlessExplosions, &g_quietExplosions})
                for (auto& [original, copy] : *list)
                    if (copy == form)
                        return true;
            return false;
        }

        void __fastcall ExplosionInitHook(TESObjectREFR* explosion)
        {
            bool fresh = explosion && !*reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(explosion) +
                addr::kExplosionProcess);
            reinterpret_cast<void(__fastcall*)(TESObjectREFR*)>(g_explosionInit)(explosion);
            static std::atomic<int> s_saidThread{0};
            NoteThread("The explosion hook", s_saidThread);
            if (!fresh || !explosion->baseForm || explosion->baseForm->typeID != kFormType_BGSExplosion ||
                IsOurHarmless(explosion->baseForm))
                return;
            coop::Pose at;
            if (!GetPose(explosion, at))
                return;
            auto* source = *reinterpret_cast<TESObjectREFR* const*>(reinterpret_cast<const uint8_t*>(explosion) +
                addr::kExplosionSource);
            std::lock_guard<std::mutex> lock(g_explosionsLock);
            if (g_explosions.size() >= 32)
                return;
            uint8_t sourceType = source && source->baseForm ? source->baseForm->typeID : 0;
            bool objectsOwn = (sourceType == kFormType_TESObjectACTI || sourceType == kFormType_BGSTalkingActivator) &&
                ObjectFullHealth(source) > 0;
            g_explosions.push_back({explosion->baseForm->refID, at.space, at.x, at.y, at.z, source && source == Player(),
                objectsOwn});
            LOG_DEBUG("Explosion %08X (%08X) at %.0f, %.0f, %.0f by %08X", explosion->refID, explosion->baseForm->refID,
                at.x, at.y, at.z, source ? source->refID : 0);
        }
    }

    bool WatchExplosions()
    {
        if (g_explosionInit)
            return true;
        g_mainThread = GetCurrentThreadId();
        auto* slot = reinterpret_cast<uintptr_t*>(addr::kExplosionInitSlot);
        DWORD old;
        if (VirtualProtect(slot, 4, PAGE_READWRITE, &old))
        {
            g_explosionInit = *slot;
            *slot = reinterpret_cast<uintptr_t>(&ExplosionInitHook);
            VirtualProtect(slot, 4, old, &old);
        }
        if (g_explosionInit && g_explosionInit != addr::kExplosionInit)
            LOG_INFO("Explosions: another plugin hooks their start too (%08X); ours passes on to it",
                static_cast<unsigned>(g_explosionInit));
        return g_explosionInit != 0;
    }

    std::vector<SeenExplosion> TakeExplosions()
    {
        std::lock_guard<std::mutex> lock(g_explosionsLock);
        return std::move(g_explosions);
    }

    bool ShowExplosion(uint32_t formId, uint32_t space, float x, float y, float z)
    {
        TESForm* form = LookupForm(formId);
        TESForm* where = LookupForm(space);
        if (!g_compiled || !g_placeAt || !Player() || !form || form->typeID != kFormType_BGSExplosion || !where ||
            (where->typeID != kFormType_TESWorldSpace && where->typeID != kFormType_TESObjectCELL))
            return false;
        BGSExplosion* harmless = HarmlessExplosion(static_cast<BGSExplosion*>(form));
        if (!harmless)
            return false;
        g_scripts->CallFunctionAlt(g_placeAt, Player(), 5, harmless, where, FloatArg(x), FloatArg(y), FloatArg(z));
        return true;
    }

    bool IsThrowRelease(int action)
    {
        return action == HighProcess::kAnimAction_Attack_Throw_Release;
    }

    bool IsReloadAction(int action)
    {
        return action == HighProcess::kAnimAction_Reload;
    }

    void Remove(TESObjectREFR* ref)
    {
        if (g_compiled && ref)
            g_scripts->CallFunctionAlt(g_remove, ref, 0);
    }

    namespace
    {
        coop::ParkedActors g_parked;
        bool g_saidManyParked = false;
        uint64_t g_parkedCount = 0, g_reusedCount = 0;

        TESObjectREFR* ParkedRef(uint32_t id)
        {
            TESObjectREFR* ref = LookupRef(id);
            return ref && IsActor(ref) && ref != Player() && !(ref->flags & layout::kRefDeleted) ? ref : nullptr;
        }
    }

    void Park(TESObjectREFR* ref, uint32_t key)
    {
        if (!g_compiled || !ref)
            return;
        if (!IsActor(ref) || ref == Player())
        {
            Remove(ref);
            return;
        }
        if (g_disable)
            g_scripts->CallFunctionAlt(g_disable, ref, 0);
        g_parked.Park(ref->refID, key, key != 0 && !IsDead(ref));
        ++g_parkedCount;
        if (g_parked.Size() >= coop::ParkedActors::kWarnAt && !g_saidManyParked)
        {
            g_saidManyParked = true;
            LOG_WARN("Parked: %zu actors of ours switched off, waiting to be reused or deleted at the next load",
                g_parked.Size());
        }
    }

    TESObjectREFR* TakeParked(uint32_t key)
    {
        if (!g_compiled || !Player())
            return nullptr;
        uint32_t id = g_parked.Take(key, [](uint32_t id) {
            TESObjectREFR* ref = ParkedRef(id);
            return ref && !IsDead(ref);
        });
        TESObjectREFR* ref = id ? ParkedRef(id) : nullptr;
        if (!ref)
            return nullptr;
        if (g_enable)
            g_scripts->CallFunctionAlt(g_enable, ref, 0);
        BringToPlayer(ref);
        ++g_reusedCount;
        return ref;
    }

    std::vector<uint32_t> ParkedRefIds()
    {
        g_parked.Prune([](uint32_t id) { return ParkedRef(id) != nullptr; });
        return g_parked.Ids();
    }

    void ForgetParked()
    {
        g_parked.Clear();
        g_saidManyParked = false;
    }

    std::tuple<size_t, uint64_t, uint64_t> ParkedCounts() { return {g_parked.Size(), g_parkedCount, g_reusedCount}; }

    namespace
    {
        std::string Safe(const char* text)
        {
            std::string safe(text ? text : "");
            std::replace(safe.begin(), safe.end(), '|', '/');
            return safe;
        }
    }

    void Notify(const char* text)
    {
        if (g_compiled && Player())
            g_scripts->CallFunctionAlt(g_notify, Player(), 1, Safe(text).c_str());
    }

    void Notify(const char* text, float seconds)
    {
        if (!g_compiled || !Player())
            return;
        g_scripts->CallFunctionAlt(g_notifyFor, Player(), 2, Safe(text).c_str(), FloatArg(seconds));
    }

    bool AiStateBits(TESObjectREFR* ref, uint32_t& out)
    {
        NVSEArrayVarInterface::Element result;
        if (!g_aiState || !IsActor(ref) || !g_scripts->CallFunction(g_aiState, ref, nullptr, &result, 0))
            return false;
        out = static_cast<uint32_t>(result.GetNumber());
        return true;
    }

    int AnimAction(TESObjectREFR* ref) { return CurrentAction(ref); }

    int KnockedState(TESObjectREFR* ref)
    {
        // MiddleHighProcess +0x13C (KNOCK_STATE): pushed, falling, down, getting up
        auto* process = IsActor(ref) ? static_cast<Actor*>(ref)->baseProcess : nullptr;
        return process && process->processLevel <= 1 ? reinterpret_cast<const uint8_t*>(process)[0x13C] : 0;
    }

    namespace
    {
        // BaseProcess::PushActorAway (process vtable +0x418)
        struct PushFrom { float x, y, z; };
        using PushFn = void(__thiscall*)(void*, TESObjectREFR*, PushFrom, float);
        constexpr uint32_t kPushSlot = 0x418 / 4;
        std::map<uintptr_t, PushFn> g_pushOrig;   // process vtable -> its own push
        std::vector<PushSeen> g_pushes;
        bool g_replayingPush = false;

        void __fastcall PushHook(void* process, void*, TESObjectREFR* actor, PushFrom from, float force)
        {
            auto it = g_pushOrig.find(*reinterpret_cast<uintptr_t*>(process));
            if (!g_replayingPush && actor && g_pushes.size() < 64)
                g_pushes.push_back({actor->refID, from.x, from.y, from.z, force});
            if (it != g_pushOrig.end())
                it->second(process, actor, from, force);
        }
    }

    void WatchPushes(TESObjectREFR* actor)
    {
        void* process = actor && IsActor(actor) ? static_cast<Actor*>(actor)->baseProcess : nullptr;
        if (!process)
            return;
        auto** table = *reinterpret_cast<void***>(process);
        uintptr_t key = reinterpret_cast<uintptr_t>(table);
        if (g_pushOrig.count(key) || table[kPushSlot] == reinterpret_cast<void*>(&PushHook))
            return;
        DWORD old;
        if (!VirtualProtect(&table[kPushSlot], 4, PAGE_READWRITE, &old))
            return;
        g_pushOrig[key] = reinterpret_cast<PushFn>(table[kPushSlot]);
        table[kPushSlot] = reinterpret_cast<void*>(&PushHook);
        VirtualProtect(&table[kPushSlot], 4, old, &old);
        LOG_INFO("Pushes: watching the pushes of processes of table %08X", static_cast<unsigned>(key));
    }

    std::vector<PushSeen> TakePushes() { return std::move(g_pushes); }

    bool PushLike(TESObjectREFR* actor, float x, float y, float z, float force)
    {
        void* process = actor && IsActor(actor) && !IsDead(actor) ? static_cast<Actor*>(actor)->baseProcess : nullptr;
        if (!process)
            return false;
        auto** table = *reinterpret_cast<void***>(process);
        g_replayingPush = true;
        reinterpret_cast<PushFn>(table[kPushSlot])(process, actor, PushFrom{x, y, z}, force);
        g_replayingPush = false;
        return true;
    }

    void KnockOver(TESObjectREFR* ref)
    {
        if (g_knockOver && Player() && IsActor(ref))
            g_scripts->CallFunctionAlt(g_knockOver, Player(), 1, ref);
    }

    void ConsolePrint(const char* text)
    {
        if (g_print && Player())
            g_scripts->CallFunctionAlt(g_print, Player(), 1, text);
    }

    namespace
    {

        bool SameType(uint8_t type, uint8_t wanted) { return type == wanted; }

        bool ItemType(uint8_t type, uint8_t)
        {
            using IsInventoryTypeFn = bool(__cdecl*)(UInt32 formType);
            return reinterpret_cast<IsInventoryTypeFn>(addr::kIsInventoryObjectType)(type);
        }

        void AddRefs(const TESObjectCELL* cell, TypeTest test, uint8_t baseType, std::vector<TESObjectREFR*>& out,
            const TESObjectREFR* around, float range, bool skipPersistent)
        {
            if (!cell)
                return;
            for (auto* node = &cell->objectList.m_listHead; node; node = node->next)
            {
                TESObjectREFR* ref = node->data;
                if (!ref || !ref->baseForm || !test(ref->baseForm->typeID, baseType))
                    continue;
                if (skipPersistent && (ref->flags & layout::kRefPersistent))
                    continue;
                if (around)
                {
                    float dx = ref->posX - around->posX, dy = ref->posY - around->posY;
                    if (dx * dx + dy * dy > range * range)
                        continue;
                }
                out.push_back(ref);
            }
        }

    }

    void RefsNear(TypeTest test, uint8_t baseType, std::vector<TESObjectREFR*>& out, float range, bool alsoFarInteriors)
    {
        out.clear();
        TESObjectREFR* player = Player();
        TESObjectCELL* cell = player ? player->parentCell : nullptr;
        if (!cell)
            return;
        if (alsoFarInteriors)
            for (const TESObjectCELL* room : FarInteriorCells())
                if (room != cell)
                    AddRefs(room, test, baseType, out, nullptr, 0, false);
        const void* world = At<const void*>(cell, layout::kCellWorldSpace);
        if (!world)
        {
            AddRefs(cell, test, baseType, out, nullptr, 0, false);
            return;
        }
        const void* tes = *reinterpret_cast<const void* const*>(layout::kTesSingleton);
        const void* grid = tes ? At<const void*>(tes, layout::kTesGridCells) : nullptr;
        if (grid)
        {
            uint32_t size = At<uint32_t>(grid, layout::kGridSize);
            auto* cells = At<TESObjectCELL* const*>(grid, layout::kGridCellArray);
            if (cells && size <= 15)
                for (uint32_t i = 0; i < size * size; ++i)
                    AddRefs(cells[i], test, baseType, out, player, range, true);
        }
        AddRefs(At<const TESObjectCELL*>(world, layout::kWorldPersistentCell), test, baseType, out, player, range, false);
    }

    int LoadedGrid()
    {
        const void* tes = *reinterpret_cast<const void* const*>(layout::kTesSingleton);
        const void* grid = tes ? At<const void*>(tes, layout::kTesGridCells) : nullptr;
        uint32_t size = grid ? At<uint32_t>(grid, layout::kGridSize) : 0;
        return size >= 3 && size <= 15 && (size & 1) ? static_cast<int>(size) : 5;
    }

    bool InMenuMode()
    {
        return reinterpret_cast<bool(__cdecl*)()>(addr::kInMenuMode)();
    }

    namespace
    {
        bool ReadMenuStack(uint32_t (&ids)[addr::kMenuStackSlots])
        {
            __try
            {
                auto* manager = *reinterpret_cast<const uint8_t* const*>(addr::kInterfaceManager);
                if (!manager)
                    return false;
                for (int i = 0; i < addr::kMenuStackSlots; ++i)
                    ids[i] = reinterpret_cast<const uint32_t*>(manager + addr::kMenuStack)[i];
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        const char* MenuName(uint32_t id)
        {
            switch (id)
            {
            case 1001: return "message";
            case 1002: return "inventory";
            case 1003: return "stats";
            case 1004: return "HUD";
            case 1007: return "loading";
            case 1008: return "container";
            case 1009: return "dialogue";
            case 1012: return "sleep/wait";
            case 1013: return "pause menu";
            case 1014: return "lockpick";
            case 1016: return "quantity";
            case 1023: return "map";
            case 1027: return "level up";
            case 1053: return "barter";
            case 1055: return "hacking";
            case 1056: return "VATS";
            case 1057: return "computer";
            default: return nullptr;
            }
        }
    }

    void OpenMenus(char* out, size_t size)
    {
        if (!out || !size)
            return;
        out[0] = 0;
        uint32_t ids[addr::kMenuStackSlots] = {};
        if (!ReadMenuStack(ids))
        {
            std::snprintf(out, size, "?");
            return;
        }
        size_t used = 0;
        for (uint32_t id : ids)
        {
            if (!id || used + 1 >= size)
                continue;
            const char* name = MenuName(id);
            int n = name ? std::snprintf(out + used, size - used, "%s%s", used ? ", " : "", name)
                         : std::snprintf(out + used, size - used, "%s%u", used ? ", " : "", id);
            if (n > 0)
                used += static_cast<size_t>(n) < size - used ? static_cast<size_t>(n) : size - used - 1;
        }
    }

    bool MenuOpen(uint32_t menu)
    {
        uint32_t ids[addr::kMenuStackSlots] = {};
        if (!ReadMenuStack(ids))
            return false;
        for (uint32_t id : ids)
            if (id == menu)
                return true;
        return false;
    }

    bool OnlyPauseMenuUp()
    {
        uint32_t ids[addr::kMenuStackSlots] = {};
        if (!ReadMenuStack(ids))
            return false;
        bool pause = false;
        for (uint32_t id : ids)
        {
            if (id == 1013)
                pause = true;
            else if (id)
                return false;
        }
        const auto* visible = reinterpret_cast<const uint8_t*>(0x011F308F);
        for (uint32_t id = 1001; id <= 1084; ++id)
            if (id != 1004 && id != 1013 && visible[id])
                return false;
        return pause;
    }

    // the Pip-Boy is up (inventory, stats or map). Its pages aren't in the menu stack: the per-menu "visible"
    // bytes, as NVSE's MenuMode reads them (0x011F308F + menu id)
    bool PipBoyOpen()
    {
        const auto* visible = reinterpret_cast<const uint8_t*>(0x011F308F);
        return visible[1002] || visible[1003] || visible[1023];
    }

    int GroupByName(const char* name)
    {
        for (uint16_t g = 0; g < addr::kAnimGroupCount; ++g)
            if (const char* n = PlayableGroupName(g); n && _stricmp(n, name) == 0)
                return g;
        return -1;
    }

    bool QuantityPromptOpen()
    {
        uint32_t ids[addr::kMenuStackSlots] = {};
        if (!ReadMenuStack(ids))
            return false;
        for (uint32_t id : ids)
            if (id == 1016)
                return true;
        return false;
    }

    bool SetFieldOfView(int degrees)
    {
        static float s_world = 0;
        TESObjectREFR* player = Player();
        if (!player || !g_fovNow)
            return false;
        NVSEArrayVarInterface::Element world, hands;
        if (!g_scripts->CallFunction(g_fovNow, player, nullptr, &world, 1, 0u) ||
            !g_scripts->CallFunction(g_fovNow, player, nullptr, &hands, 1, 1u))
            return false;
        if (!s_world)
            s_world = static_cast<float>(world.GetNumber());
        float want = degrees ? static_cast<float>(degrees) : s_world;
        if (want < 30 || want > 150)
            return false;
        char line[64];
        std::snprintf(line, sizeof(line), "fov %.0f %.0f", want, hands.GetNumber());
        RunConsoleLine(line);
        LOG_INFO("Field of view: %.0f (the game's own: %.0f)", want, s_world);
        return true;
    }

    int ExteriorCellBuffer()
    {
        const auto* setting = reinterpret_cast<const uint8_t*>(addr::kSettingExteriorCellBuffer);
        const char* name = *reinterpret_cast<const char* const*>(setting + 8);
        auto at = reinterpret_cast<uintptr_t>(name);
        if (at < 0x00400000 || at >= 0x02000000 || std::strcmp(name, "uExterior Cell Buffer:General") != 0)
            return -1;
        return static_cast<int>(*reinterpret_cast<const uint32_t*>(setting + 4));
    }

    float LoadedReach()
    {
        return static_cast<float>((LoadedGrid() - 1) / 2) * 4096.0f;
    }

    namespace
    {
        bool MovableType(uint8_t type, uint8_t)
        {
            return type == kFormType_BGSMovableStatic || type == kFormType_TESObjectCONT;
        }

        std::map<uint32_t, bool> g_movable;

        bool IsMovable(TESObjectREFR* ref)
        {
            auto it = g_movable.find(ref->refID);
            if (it != g_movable.end())
                return it->second;
            NVSEArrayVarInterface::Element result;
            if (!g_isMobile || !ref->GetNiNode() || !g_scripts->CallFunction(g_isMobile, ref, nullptr, &result, 0))
                return false;
            if (g_movable.size() > 20000)
                g_movable.clear();
            return g_movable[ref->refID] = result.GetNumber() != 0;
        }
    }

    void MovablesNear(std::vector<TESObjectREFR*>& out, float range, bool alsoFarInteriors)
    {
        std::vector<TESObjectREFR*> candidates;
        RefsNear(MovableType, 0, candidates, range, alsoFarInteriors);
        out.clear();
        for (TESObjectREFR* ref : candidates)
            if ((ref->refID >> 24) != 0xFF && IsMovable(ref))
                out.push_back(ref);
    }

    bool Get3DPosition(TESObjectREFR* ref, float& x, float& y, float& z)
    {
        const auto* node = ref ? reinterpret_cast<const uint8_t*>(ref->GetNiNode()) : nullptr;
        if (!node)
            return false;
        const auto* p = reinterpret_cast<const float*>(node + layout::kNodeWorldTranslate);
        x = p[0];
        y = p[1];
        z = p[2];
        return true;
    }

    void DoorsNear(std::vector<TESObjectREFR*>& out, float range, bool alsoFarInteriors)
    {
        RefsNear(SameType, kFormType_TESObjectDOOR, out, range, alsoFarInteriors);
    }

    void ContainersNear(std::vector<TESObjectREFR*>& out, float range, bool alsoFarInteriors)
    {
        RefsNear(SameType, kFormType_TESObjectCONT, out, range, alsoFarInteriors);
    }

    void TerminalsNear(std::vector<TESObjectREFR*>& out, float range, bool alsoFarInteriors)
    {
        RefsNear(SameType, kFormType_BGSTerminal, out, range, alsoFarInteriors);
    }

    bool ReadTerminal(TESObjectREFR* ref, net::TerminalState& out)
    {
        if (!ref || !ref->baseForm || ref->baseForm->typeID != kFormType_BGSTerminal)
            return false;
        void* list = &ref->extraDataList;
        out.ref = ref->refID;
        out.state = reinterpret_cast<uint8_t(__thiscall*)(void*)>(0x0041BF50)(list);
        out.lock = reinterpret_cast<int8_t(__thiscall*)(void*)>(0x0041C060)(list);
        return true;
    }

    void WriteTerminal(TESObjectREFR* ref, const net::TerminalState& state)
    {
        if (!ref || !ref->baseForm || ref->baseForm->typeID != kFormType_BGSTerminal)
            return;
        void* list = &ref->extraDataList;
        reinterpret_cast<void(__thiscall*)(void*, uint8_t)>(0x0041BE10)(list, state.state);
        reinterpret_cast<void(__thiscall*)(void*, int8_t)>(0x0041BF80)(list, state.lock);
        using MarkFn = void(__thiscall*)(TESObjectREFR*, uint32_t);
        reinterpret_cast<MarkFn>((*reinterpret_cast<void***>(ref))[0x12])(ref, 0x80000000u);
    }

    void ActorsNear(std::vector<TESObjectREFR*>& out, float range)
    {
        RefsNear([](uint8_t type, uint8_t) { return type == kFormType_TESNPC || type == kFormType_TESCreature; }, 0,
            out, range);
        out.erase(std::remove_if(out.begin(), out.end(), [](TESObjectREFR* r) { return !IsActor(r); }), out.end());
    }

    namespace
    {
        struct ListNode { void* data; ListNode* next; };

        template <typename F> void ForEachIn(const void* list, F f)
        {
            for (auto* node = static_cast<const ListNode*>(list); node; node = node->next)
                if (node->data)
                    f(node->data);
        }

        TESForm* QuestById(uint32_t id)
        {
            TESForm* form = LookupForm(id);
            return form && form->typeID == kFormType_TESQuest ? form : nullptr;
        }

        // each variable of a quest's script (TESQuest +0x5C ScriptLocals, +0x0C list of
        // ScriptLocalVariable: id +0, value +8, whole number flag +0x10)
        template <class F>
        void ForLocals(const uint8_t* locals, F&& fn)
        {
            if (!locals)
                return;
            const void* const* node = *reinterpret_cast<const void* const* const*>(locals + 0x0C);
            for (int guard = 0; node && guard < 512; ++guard)
            {
                auto* var = static_cast<uint8_t*>(const_cast<void*>(node[0]));
                if (var)
                    fn(*reinterpret_cast<uint32_t*>(var), *reinterpret_cast<uint64_t*>(var + 8));
                node = static_cast<const void* const*>(node[1]);
            }
        }

        template <class F>
        void ForQuestVars(const TESForm* quest, F&& fn)
        {
            ForLocals(At<const uint8_t*>(quest, 0x5C), fn);
        }

        // an object's script variables (ExtraScript 0x0D: script +0x0C, ScriptLocals +0x10)
        template <class F>
        void ForRefVars(TESObjectREFR* ref, F&& fn)
        {
            using GetByTypeFn = const void*(__thiscall*)(const void* list, uint8_t type);
            if (!ref)
                return;
            const void* extra = reinterpret_cast<GetByTypeFn>(addr::kExtraListGetByType)(&ref->extraDataList, 0x0D);
            if (extra)
                ForLocals(At<const uint8_t*>(extra, 0x10), fn);
        }

        void ReadQuestInto(const TESForm* quest, QuestInfo& q)
        {
            q.id = quest->refID;
            q.flags = At<uint8_t>(quest, layout::kQuestFlags);
            q.stage = At<uint8_t>(quest, layout::kQuestCurrentStage);
            q.delay = At<float>(quest, layout::kQuestDelay);
            const char* name = At<const char*>(quest, layout::kQuestEditorId);
            uint16_t length = At<uint16_t>(quest, layout::kQuestEditorId + 4);
            q.name = name && length < 200 ? std::string(name, length) : std::string();
            ForEachIn(reinterpret_cast<const char*>(quest) + layout::kQuestStages, [&](void* stage)
            {
                if (At<uint8_t>(stage, layout::kStageDone))
                    q.done.push_back(At<uint8_t>(stage, layout::kStageId));
            });
            ForEachIn(reinterpret_cast<const char*>(quest) + layout::kQuestObjectives, [&](void* item)
            {
                if (*static_cast<uintptr_t*>(item) == addr::kQuestObjectiveVtbl)
                    q.objectives.push_back({At<uint32_t>(item, layout::kObjectiveId),
                        At<uint32_t>(item, layout::kObjectiveStatus)});
            });
            ForQuestVars(quest, [&](uint32_t id, uint64_t& bits) { q.vars.push_back({id, bits}); });
        }
    }

    void ReadQuests(std::vector<QuestInfo>& out, bool all)
    {
        out.clear();
        const void* data = *reinterpret_cast<const void* const*>(addr::kDataHandler);
        if (!data)
            return;
        ForEachIn(static_cast<const char*>(data) + layout::kDataHandlerQuests, [&](void* quest)
        {
            QuestInfo q;
            ReadQuestInto(static_cast<TESForm*>(quest), q);
            if (all || (q.flags & 0x63) || !q.done.empty())
                out.push_back(std::move(q));
        });
    }

    bool ReadQuest(uint32_t id, QuestInfo& out)
    {
        TESForm* quest = QuestById(id);
        if (!quest)
            return false;
        out = QuestInfo{};
        ReadQuestInto(quest, out);
        return true;
    }

    void ReadRefVars(TESObjectREFR* ref, std::vector<std::pair<uint32_t, uint64_t>>& out)
    {
        out.clear();
        ForRefVars(ref, [&](uint32_t id, uint64_t& bits) { out.push_back({id, bits}); });
    }

    void WriteRefVars(TESObjectREFR* ref, const std::vector<std::pair<uint32_t, uint64_t>>& vars)
    {
        ForRefVars(ref, [&](uint32_t id, uint64_t& bits)
        {
            for (auto& [hostId, hostBits] : vars)
                if (hostId == id)
                    bits = hostBits;
        });
    }

    // every global (DataHandler +0xE8): id, editor id, constant, value
    void ForEachGlobal(const std::function<void(uint32_t, const char*, bool, float)>& fn)
    {
        const void* data = *reinterpret_cast<const void* const*>(addr::kDataHandler);
        if (!data)
            return;
        ForEachIn(static_cast<const char*>(data) + 0xE8, [&](void* g) {
            auto* form = static_cast<TESForm*>(g);
            if (form->typeID != kFormType_TESGlobal)
                return;
            const char* name = *reinterpret_cast<const char* const*>(static_cast<const char*>(g) + 0x18);
            fn(form->refID, name ? name : "", (form->flags & 0x40) != 0,
                *reinterpret_cast<const float*>(static_cast<const char*>(g) + 0x24));
        });
    }

    void SetQuestFlags(uint32_t id, uint8_t flags)
    {
        if (TESForm* quest = QuestById(id))
            *reinterpret_cast<uint8_t*>(reinterpret_cast<char*>(quest) + layout::kQuestFlags) = flags;
    }

    void SetQuestStageDone(uint32_t id, uint8_t stage, bool done)
    {
        if (TESForm* quest = QuestById(id))
            ForEachIn(reinterpret_cast<const char*>(quest) + layout::kQuestStages, [&](void* s)
            {
                if (At<uint8_t>(s, layout::kStageId) == stage)
                    static_cast<uint8_t*>(s)[layout::kStageDone] = done ? 1 : 0;
            });
    }

    void SetQuestObjective(uint32_t id, uint32_t objective, uint32_t status)
    {
        if (TESForm* quest = QuestById(id))
            ForEachIn(reinterpret_cast<const char*>(quest) + layout::kQuestObjectives, [&](void* item)
            {
                if (*static_cast<uintptr_t*>(item) == addr::kQuestObjectiveVtbl &&
                    At<uint32_t>(item, layout::kObjectiveId) == objective)
                    *reinterpret_cast<uint32_t*>(static_cast<char*>(item) + layout::kObjectiveStatus) = status;
            });
    }

    namespace
    {
        // a friend's object scripts writing quests' variables and globals, sent to the host while it doesn't run our
        // place. ScriptRunManager::Run (0x5E2590) says which script runs; ScriptLocals::SetVariable (0x5A9290) and
        // TESGlobal::SetValue (0x46DCE0) do the writes
        struct Running
        {
            const TESForm* script;
            const void* locals;
        };
        thread_local std::vector<Running> t_running;
        std::function<void(uint32_t, uint16_t, float)> g_sendWrite;
        std::unordered_map<const void*, uint32_t> g_questOfLocals;
        uint32_t g_questsMappedAt = 0;

        // a script of its own (not a quest's, a line's or a stage's), writing something other than its own variables
        bool ObjectScriptWrites(const void* target)
        {
            if (t_running.empty())
                return false;
            const Running& r = t_running.back();
            return r.script && r.locals != target && r.script->refID && (r.script->refID >> 24) != 0xFF &&
                At<uint16_t>(r.script, 0x28) == 0;   // Script info.type: 0 object, 1 quest, 0x100 effect
        }

        uint32_t QuestOfLocals(const void* locals)
        {
            auto it = g_questOfLocals.find(locals);
            if (it != g_questOfLocals.end())
                return it->second;
            uint32_t now = GetTickCount();
            if (g_questsMappedAt && now - g_questsMappedAt < 5000)
                return 0;
            g_questsMappedAt = now ? now : 1;
            g_questOfLocals.clear();
            const void* data = *reinterpret_cast<const void* const*>(addr::kDataHandler);
            if (data)
                ForEachIn(static_cast<const char*>(data) + layout::kDataHandlerQuests, [](void* quest)
                {
                    if (const void* own = At<const void*>(quest, layout::kQuestLocals))
                        g_questOfLocals[own] = static_cast<TESForm*>(quest)->refID;
                });
            it = g_questOfLocals.find(locals);
            return it != g_questOfLocals.end() ? it->second : 0;
        }

        using RunScriptFn = bool(__thiscall*)(void*, TESForm*, TESObjectREFR*, void*, TESObjectREFR*, bool, bool, bool,
            float);
        RunScriptFn g_runScriptOriginal = nullptr;
        bool __fastcall RunScriptHook(void* manager, void*, TESForm* script, TESObjectREFR* owner, void* locals,
            TESObjectREFR* container, bool partial, bool effectStart, bool effectFinish, float seconds)
        {
            t_running.push_back({script, locals});
            bool ok = g_runScriptOriginal(manager, script, owner, locals, container, partial, effectStart, effectFinish,
                seconds);
            t_running.pop_back();
            return ok;
        }

        using SetVariableFn = void(__thiscall*)(void*, uint32_t, double);
        SetVariableFn g_setVariableOriginal = nullptr;
        void __fastcall SetVariableHook(void* locals, void*, uint32_t id, double value)
        {
            g_setVariableOriginal(locals, id, value);
            if (g_sendWrite && ObjectScriptWrites(locals))
                if (uint32_t quest = QuestOfLocals(locals))
                    g_sendWrite(quest, static_cast<uint16_t>(id), static_cast<float>(value));
        }

        using SetGlobalFn = void(__thiscall*)(TESForm*, float);
        SetGlobalFn g_setGlobalOriginal = nullptr;
        void __fastcall SetGlobalHook(TESForm* global, void*, float value)
        {
            g_setGlobalOriginal(global, value);
            if (g_sendWrite && global && ObjectScriptWrites(nullptr) && (global->refID >> 24) != 0xFF)
                g_sendWrite(global->refID, net::FriendVarWrite::kGlobalVar, value);
        }

        // jump from the function's first `size` bytes (whole instructions, checked) to ours; the original runs from a
        // copy of them
        void* Detour(uintptr_t at, const uint8_t* expect, size_t size, const void* hook, const char* what)
        {
            auto* p = reinterpret_cast<uint8_t*>(at);
            if (std::memcmp(p, expect, size) != 0)
            {
                LOG_WARN("Friend writes: %s doesn't start as expected (%02X %02X %02X); not hooked", what, p[0], p[1],
                    p[2]);
                return nullptr;
            }
            auto* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE,
                PAGE_EXECUTE_READWRITE));
            if (!tramp)
                return nullptr;
            std::memcpy(tramp, expect, size);
            tramp[size] = 0xE9;
            int32_t back = static_cast<int32_t>((at + size) - (reinterpret_cast<uintptr_t>(tramp) + size + 5));
            std::memcpy(tramp + size + 1, &back, 4);
            FlushInstructionCache(GetCurrentProcess(), tramp, 32);
            DWORD old = 0;
            if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old))
                return nullptr;
            p[0] = 0xE9;
            int32_t to = static_cast<int32_t>(reinterpret_cast<uintptr_t>(hook) - (at + 5));
            std::memcpy(p + 1, &to, 4);
            for (size_t i = 5; i < size; ++i)
                p[i] = 0x90;
            VirtualProtect(p, size, old, &old);
            FlushInstructionCache(GetCurrentProcess(), p, size);
            return tramp;
        }
    }

    namespace
    {
        // Actor::SetWantWeaponDrawn (0x8A6840): a copy's or another player's character's own AI doesn't draw or put
        // away its weapon; ours does, as the host's NPC or the player has it
        using WantWeaponFn = void(__thiscall*)(TESObjectREFR*, bool);
        WantWeaponFn g_wantWeaponOriginal = nullptr;
        uint32_t g_weaponsRefused = 0;
        void __fastcall WantWeaponHook(TESObjectREFR* actor, void*, bool out)
        {
            if (!g_ourWeaponCall && actor && (g_copyRefs.count(actor->refID) || IsStandIn(actor)))
            {
                ++g_weaponsRefused;
                return;
            }
            g_wantWeaponOriginal(actor, out);
        }
    }

    bool HookCopyWeapons()
    {
        static bool s_done = false;
        if (s_done)
            return g_wantWeaponOriginal != nullptr;
        s_done = true;
        static const uint8_t kStart[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x10};   // push ebp; mov ebp,esp; sub esp,10h
        g_wantWeaponOriginal = reinterpret_cast<WantWeaponFn>(Detour(addr::kActorSetWeaponOut, kStart, sizeof(kStart),
            reinterpret_cast<const void*>(&WantWeaponHook), "Actor::SetWantWeaponDrawn"));
        LOG_INFO("Copies: %s", g_wantWeaponOriginal ? "draw and put away their weapons only as the host's NPC or the "
            "player does" : "weapon hook not set");
        return g_wantWeaponOriginal != nullptr;
    }

    uint32_t CopyWeaponsRefused()
    {
        return g_weaponsRefused;
    }

    bool HookFriendWrites()
    {
        static bool s_done = false, s_ok = false;
        if (s_done)
            return s_ok;
        s_done = true;
        static const uint8_t kRunScript[] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};                    // push ebp; mov ebp,esp; push -1
        static const uint8_t kSetVariable[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x20};            // ...; sub esp,20h
        static const uint8_t kSetGlobal[] = {0x55, 0x8B, 0xEC, 0x51, 0x89, 0x4D, 0xFC};       // ...; push ecx; mov [ebp-4],ecx
        g_runScriptOriginal = reinterpret_cast<RunScriptFn>(Detour(0x005E2590, kRunScript, sizeof(kRunScript),
            reinterpret_cast<const void*>(&RunScriptHook), "ScriptRunManager::Run"));
        if (!g_runScriptOriginal)
            return false;
        g_setVariableOriginal = reinterpret_cast<SetVariableFn>(Detour(0x005A9290, kSetVariable, sizeof(kSetVariable),
            reinterpret_cast<const void*>(&SetVariableHook), "ScriptLocals::SetVariable"));
        g_setGlobalOriginal = reinterpret_cast<SetGlobalFn>(Detour(0x0046DCE0, kSetGlobal, sizeof(kSetGlobal),
            reinterpret_cast<const void*>(&SetGlobalHook), "TESGlobal::SetValue"));
        s_ok = g_setVariableOriginal && g_setGlobalOriginal;
        LOG_INFO("Friend writes: %s", s_ok ? "quest variables and globals our object scripts set can go to the host" :
            "not hooked");
        return s_ok;
    }

    void SetFriendWrites(std::function<void(uint32_t, uint16_t, float)> send)
    {
        g_sendWrite = std::move(send);
    }

    bool ApplyFriendWrite(uint32_t form, uint16_t var, float value)
    {
        if (var == net::FriendVarWrite::kGlobalVar)
            return SetGlobalNumber(form, value);
        TESForm* quest = QuestById(form);
        bool set = false;
        if (quest)
            ForQuestVars(quest, [&](uint32_t v, uint64_t& bits)
            {
                if (v == var)
                {
                    double d = value;
                    std::memcpy(&bits, &d, 8);
                    set = true;
                }
            });
        return set;
    }

    void QuestFingerprints(std::vector<std::pair<uint32_t, uint32_t>>& out)
    {
        out.clear();
        const void* data = *reinterpret_cast<const void* const*>(addr::kDataHandler);
        if (!data)
            return;
        ForEachIn(static_cast<const char*>(data) + layout::kDataHandlerQuests, [&](void* quest)
        {
            uint32_t h = 2166136261u;
            auto mix = [&](uint32_t v)
            {
                for (int i = 0; i < 4; ++i, v >>= 8)
                    h = (h ^ (v & 0xFF)) * 16777619u;
            };
            mix(At<uint8_t>(quest, layout::kQuestFlags));
            mix(At<uint8_t>(quest, layout::kQuestCurrentStage));
            ForEachIn(static_cast<char*>(quest) + layout::kQuestStages, [&](void* st)
            {
                mix(At<uint8_t>(st, layout::kStageId) | (At<uint8_t>(st, layout::kStageDone) << 8));
            });
            ForEachIn(static_cast<char*>(quest) + layout::kQuestObjectives, [&](void* item)
            {
                if (*static_cast<uintptr_t*>(item) == addr::kQuestObjectiveVtbl)
                {
                    mix(At<uint32_t>(item, layout::kObjectiveId));
                    mix(At<uint32_t>(item, layout::kObjectiveStatus));
                }
            });
            ForQuestVars(static_cast<TESForm*>(quest), [&](uint32_t id, uint64_t& bits)
            {
                mix(id);
                mix(static_cast<uint32_t>(bits));
                mix(static_cast<uint32_t>(bits >> 32));
            });
            out.push_back({static_cast<TESForm*>(quest)->refID, h});
        });
    }

    constexpr size_t kQuestLocals = 0x5C;
    constexpr uintptr_t kCreateEventList = 0x005ABF60;  // Script::CreateEventList
    void* DetachedScriptOf(void** slot);

    void WriteQuest(const QuestInfo& q)
    {
        TESForm* quest = QuestById(q.id);
        if (!quest)
            return;
        char* base = reinterpret_cast<char*>(quest);
        base[layout::kQuestFlags] = static_cast<char>(q.flags);
        base[layout::kQuestCurrentStage] = static_cast<char>(q.stage);
        ForEachIn(base + layout::kQuestStages, [&](void* st)
        {
            uint8_t id = At<uint8_t>(st, layout::kStageId);
            bool done = std::find(q.done.begin(), q.done.end(), id) != q.done.end();
            static_cast<uint8_t*>(st)[layout::kStageDone] = done ? 1 : 0;
        });
        if (!q.vars.empty() && !At<void*>(quest, kQuestLocals))
        {
            void** slot = reinterpret_cast<void**>(reinterpret_cast<char*>(quest) + layout::kQuestScript);
            void* script = *slot ? *slot : DetachedScriptOf(slot);
            if (script)
                if (void* locals = reinterpret_cast<void*(__thiscall*)(void*)>(kCreateEventList)(script))
                {
                    *reinterpret_cast<void**>(reinterpret_cast<char*>(quest) + kQuestLocals) = locals;
                    LOG_INFO("Quests: %08X had no variables here (its script never ran); made them for the host's",
                        q.id);
                }
        }
        if (!q.vars.empty())
            ForQuestVars(quest, [&](uint32_t id, uint64_t& bits)
            {
                for (auto& [hostId, hostBits] : q.vars)
                    if (hostId == id)
                        bits = hostBits;
            });
        ForEachIn(base + layout::kQuestObjectives, [&](void* item)
        {
            if (*static_cast<uintptr_t*>(item) != addr::kQuestObjectiveVtbl)
                return;
            uint32_t id = At<uint32_t>(item, layout::kObjectiveId);
            for (auto& [objective, status] : q.objectives)
                if (objective == id)
                    *reinterpret_cast<uint32_t*>(static_cast<char*>(item) + layout::kObjectiveStatus) = status;
        });
    }

    namespace
    {
        std::string GameString(const void* at)
        {
            const char* text = At<const char*>(at, 0);
            uint16_t length = At<uint16_t>(at, 4);
            return text && length < 1000 ? std::string(text, length) : std::string();
        }
    }

    std::string QuestName(uint32_t id)
    {
        TESForm* quest = QuestById(id);
        return quest ? GameString(reinterpret_cast<char*>(quest) + layout::kQuestName) : std::string();
    }

    namespace
    {
        std::vector<coop::DetachedSlot> g_detachedQuestScripts;
        Cmd_Execute g_hasScriptCommand = nullptr;
        bool g_inHasScriptCommand = false;

        bool HasScriptCommandWithQuestScripts(COMMAND_ARGS)
        {
            if (g_inHasScriptCommand)
                return g_hasScriptCommand(PASS_COMMAND_ARGS);
            g_inHasScriptCommand = true;
            bool done = coop::WithDetachedPutBack(g_detachedQuestScripts, [&] {
                return g_hasScriptCommand(PASS_COMMAND_ARGS);
            });
            g_inHasScriptCommand = false;
            return done;
        }

        void GuardHasScriptCommand()
        {
            if (g_hasScriptCommand || !g_cmdTable)
                return;
            auto* info = const_cast<CommandInfo*>(g_cmdTable->GetByName("HasScriptCommand"));
            if (!info || !info->execute)
                return LOG_WARN("Quests: no HasScriptCommand to guard");
            g_hasScriptCommand = info->execute;
            info->execute = HasScriptCommandWithQuestScripts;
            LOG_INFO("Quests: HasScriptCommand sees detached quests' scripts while it reads");
        }
    }

    size_t DetachQuestScripts(bool (*accept)(uint32_t id, const void* context), const void* context)
    {
        GuardHasScriptCommand();
        const void* data = *reinterpret_cast<const void* const*>(addr::kDataHandler);
        if (!data)
            return 0;
        size_t detached = 0;
        ForEachIn(static_cast<const char*>(data) + layout::kDataHandlerQuests, [&](void* quest)
        {
            void** slot = reinterpret_cast<void**>(static_cast<char*>(quest) + layout::kQuestScript);
            uint32_t id = static_cast<TESForm*>(quest)->refID;
            if (*slot && accept(id, context))
            {
                g_detachedQuestScripts.push_back({slot, *slot});
                *slot = nullptr;
                ++detached;
            }
        });
        return detached;
    }

    void* DetachedScriptOf(void** slot)
    {
        for (const coop::DetachedSlot& d : g_detachedQuestScripts)
            if (d.slot == slot)
                return d.script;
        return nullptr;
    }

    size_t PutBackQuestScripts()
    {
        size_t count = g_detachedQuestScripts.size();
        for (const coop::DetachedSlot& d : g_detachedQuestScripts)
            if (!*d.slot)
                *d.slot = d.script;
        g_detachedQuestScripts.clear();
        return count;
    }

    std::vector<std::pair<uint32_t, double>> QuestVariables(uint32_t id)
    {
        std::vector<std::pair<uint32_t, double>> out;
        TESForm* quest = QuestById(id);
        const void* locals = quest ? At<const void*>(quest, layout::kQuestLocals) : nullptr;
        const void* vars = locals ? At<const void*>(locals, layout::kLocalsVars) : nullptr;
        if (vars)
            ForEachIn(vars, [&](void* v)
            {
                out.push_back({At<uint32_t>(v, layout::kVarId), At<double>(v, layout::kVarValue)});
            });
        return out;
    }

    void* QuestScript(uint32_t id)
    {
        TESForm* quest = QuestById(id);
        return quest ? At<void*>(quest, layout::kQuestScript) : nullptr;
    }

    void* SwapQuestScript(uint32_t id, void* script)
    {
        TESForm* quest = QuestById(id);
        if (!quest)
            return nullptr;
        void** slot = reinterpret_cast<void**>(reinterpret_cast<char*>(quest) + layout::kQuestScript);
        void* old = *slot;
        *slot = script;
        return old;
    }

    bool ShowObjective(uint32_t quest, uint32_t objective, bool on)
    {
        TESForm* q = QuestById(quest);
        return g_objectiveShown && q && Player() &&
            g_scripts->CallFunctionAlt(g_objectiveShown, Player(), 3, q, objective, static_cast<uint32_t>(on ? 1 : 0));
    }

    bool CompleteObjective(uint32_t quest, uint32_t objective, bool on)
    {
        TESForm* q = QuestById(quest);
        return g_objectiveDone && q && Player() &&
            g_scripts->CallFunctionAlt(g_objectiveDone, Player(), 3, q, objective, static_cast<uint32_t>(on ? 1 : 0));
    }

    bool CompleteQuest(uint32_t quest)
    {
        TESForm* q = QuestById(quest);
        return g_completeQuest && q && Player() && g_scripts->CallFunctionAlt(g_completeQuest, Player(), 1, q);
    }

    bool InDialogue()
    {
        return g_inDialogue && Player() && Number(g_inDialogue, Player()) != 0;
    }

    int32_t PlayerXp() { return Player() ? static_cast<int32_t>(Number(g_xp, Player())) : 0; }
    int32_t PlayerKarma() { return Player() ? static_cast<int32_t>(Number(g_karma, Player())) : 0; }

    void GiveXp(int32_t xp)
    {
        if (g_giveXp && Player() && xp > 0)
            g_scripts->CallFunctionAlt(g_giveXp, Player(), 1, static_cast<uint32_t>(xp));
    }

    void GiveKarma(int32_t karma)
    {
        if (g_giveKarma && Player() && karma)
            g_scripts->CallFunctionAlt(g_giveKarma, Player(), 1, static_cast<uint32_t>(karma));
    }

    std::vector<ReputationInfo> ReadReputations()
    {
        std::vector<ReputationInfo> out;
        const void* data = *reinterpret_cast<const void* const*>(addr::kDataHandler);
        if (!data)
            return out;
        ForEachIn(static_cast<const char*>(data) + layout::kDataHandlerReputations, [&](void* rep)
        {
            out.push_back({static_cast<TESForm*>(rep)->refID, GameString(static_cast<char*>(rep) + layout::kReputationName),
                At<float>(rep, layout::kReputationFame), At<float>(rep, layout::kReputationInfamy)});
        });
        return out;
    }

    void WriteReputation(uint32_t form, float fame, float infamy)
    {
        TESForm* rep = LookupForm(form);
        if (!rep || rep->typeID != kFormType_TESReputation)
            return;
        *reinterpret_cast<float*>(reinterpret_cast<char*>(rep) + layout::kReputationFame) = fame;
        *reinterpret_cast<float*>(reinterpret_cast<char*>(rep) + layout::kReputationInfamy) = infamy;
    }

    // the game's own add and remove, for the HUD note and the rank box
    void ChangeReputation(uint32_t form, float fame, float infamy)
    {
        TESForm* rep = LookupForm(form);
        if (!rep || rep->typeID != kFormType_TESReputation)
            return;
        using ChangeFn = void(__thiscall*)(TESForm*, int, float);
        const float by[2] = {infamy, fame};
        for (int kind = 1; kind >= 0; --kind)
        {
            if (by[kind] > 0)
                reinterpret_cast<ChangeFn>(addr::kReputationAdd)(rep, kind, by[kind]);
            else if (by[kind] < 0)
                reinterpret_cast<ChangeFn>(addr::kReputationRemove)(rep, kind, -by[kind]);
        }
    }

    void Greet(TESObjectREFR* actor)
    {
        if (g_greet && actor)
            g_scripts->CallFunctionAlt(g_greet, actor, 0);
    }

    TESObjectREFR* DialoguePartner()
    {
        const void* menu = *reinterpret_cast<const void* const*>(addr::kDialogMenu);
        return menu ? At<TESObjectREFR*>(menu, layout::kDialogMenuPartner) : nullptr;
    }

    Spoken SpokenNow()
    {
        Spoken out;
        const void* menu = *reinterpret_cast<const void* const*>(addr::kDialogMenu);
        const void* const* const* topicAt = menu ? At<const void* const* const*>(menu, layout::kDialogMenuTopicNode) :
            nullptr;
        const void* const* topicNode = topicAt ? *topicAt : nullptr;
        const char* topic = topicNode ? static_cast<const char*>(*topicNode) : nullptr;
        if (!topic)
            return out;
        const void* const* next = At<const void* const*>(topic, layout::kMenuTopicResponseNode);
        const void* response = nullptr;
        int guard = 0;
        for (const void* const* node = reinterpret_cast<const void* const*>(topic + layout::kMenuTopicResponses);
             node && guard < 64; node = static_cast<const void* const*>(node[1]), ++guard)
        {
            if (node == next)
                break;
            response = node[0];
        }
        if (!response)
            return out;
        out.id = reinterpret_cast<uintptr_t>(response);
        const char* text = *static_cast<const char* const*>(response);
        out.text = text ? text : "";
        const TESForm* info = At<const TESForm*>(topic, layout::kMenuTopicInfo);
        const TESForm* topicForm = At<const TESForm*>(topic, layout::kMenuTopicTopic);
        out.info = info ? info->refID : 0;
        out.topic = topicForm ? topicForm->refID : 0;
        out.response = static_cast<int>(At<uint32_t>(response, layout::kResponseNumber));
        return out;
    }

    bool IsTalking(const TESObjectREFR* actor)
    {
        return actor && At<uint8_t>(actor, layout::kIsTalking) != 0;
    }

    namespace
    {
        bool IsMine(const TESObjectREFR* ref)
        {
            if (!ref || ref->typeID != kFormType_GrenadeProjectile || !ref->baseForm ||
                ref->baseForm->typeID != kFormType_BGSProjectile)
                return false;
            uint16_t flags = static_cast<const BGSProjectile*>(ref->baseForm)->projFlags;
            return (flags & layout::kMineBaseMask) == layout::kMineBaseFlags;
        }

        constexpr size_t kMaxPuppets = 8;
        std::atomic<TESObjectREFR*> g_minePuppets[kMaxPuppets] = {};
        std::atomic<bool> g_mineFriendGame{false};
        uintptr_t g_mineReacts = 0;

        bool __fastcall MineReactsHook(TESObjectREFR* mine, void*, TESObjectREFR* target, TESObjectREFR* shooter,
            void* ownerFaction)
        {
            if (target)
            {
                for (const auto& puppet : g_minePuppets)
                    if (puppet.load(std::memory_order_relaxed) == target)
                    {
                        static std::atomic<uint32_t> s_logged{0};
                        if (mine && s_logged.exchange(mine->refID) != mine->refID)
                            LOG_DEBUG("Mines: %08X not set off by a friend's character (%08X)", mine->refID,
                                target->refID);
                        return false;
                    }
                if (g_mineFriendGame.load(std::memory_order_relaxed) && mine && (mine->refID >> 24) != 0xFF)
                    return false;
            }
            using Fn = bool(__thiscall*)(TESObjectREFR*, TESObjectREFR*, TESObjectREFR*, void*);
            uintptr_t original = g_mineReacts ? g_mineReacts : addr::kMineReactsToTarget;
            return reinterpret_cast<Fn>(original)(mine, target, shooter, ownerFaction);
        }
    }

    void MinesNear(std::vector<TESObjectREFR*>& out, float range)
    {
        RefsNear(SameType, kFormType_BGSProjectile, out, range);
        out.erase(std::remove_if(out.begin(), out.end(), [](TESObjectREFR* ref) { return !IsMine(ref); }), out.end());
    }

    int MineState(const TESObjectREFR* ref)
    {
        if (!IsMine(ref))
            return -1;
        if (ref->flags & (layout::kRefDeleted | layout::kRefDisabled))
            return net::kMineGone;
        return (At<uint32_t>(ref, layout::kProjFlags) & layout::kProjTurnedOff) ? net::kMineOff : 0;
    }

    bool TurnOffMine(TESObjectREFR* mine)
    {
        TESObjectREFR* player = Player();
        if (MineState(mine) != 0 || !player)
            return false;
        using Fn = bool(__thiscall*)(TESObjectREFR*, TESObjectREFR*, bool);
        reinterpret_cast<Fn>(addr::kProjectileTurnOff)(mine, player, true);
        return MineState(mine) == net::kMineOff;
    }

    bool MineExplosion(TESObjectREFR* mine)
    {
        if (MineState(mine) < 0 || !g_compiled || !g_placeAt || !Player() || !mine->parentCell)
            return false;
        auto* explosion = static_cast<BGSProjectile*>(mine->baseForm)->explosionForm;
        const void* world = At<const void*>(mine->parentCell, layout::kCellWorldSpace);
        const void* where = world ? world : mine->parentCell;
        if (!explosion)
            return false;
        g_scripts->CallFunctionAlt(g_placeAt, Player(), 5, explosion, where, FloatArg(mine->posX), FloatArg(mine->posY),
            FloatArg(mine->posZ));
        return true;
    }

    namespace
    {
        std::atomic<bool> g_holdLevelUp{false};
        uintptr_t g_combatCount = 0;

        int __fastcall LevelUpCombatCount(void* player, void*)
        {
            uintptr_t original = g_combatCount ? g_combatCount : addr::kPlayerCombatCount;
            int count = reinterpret_cast<int(__thiscall*)(void*)>(original)(player);
            return count < 1 && g_holdLevelUp.load(std::memory_order_relaxed) ? 1 : count;
        }
    }

    bool HoldLevelUp(bool fighting)
    {
        g_holdLevelUp.store(fighting, std::memory_order_relaxed);
        static int hooked = -1;
        if (hooked >= 0)
            return hooked == 1;
        hooked = 0;
        for (uintptr_t site : addr::kLevelUpCombatCalls)
        {
            uintptr_t was = HookCall(site, reinterpret_cast<const void*>(&LevelUpCombatCount));
            if (!was)
            {
                LOG_WARN("Level up: %08X isn't a call; a friend's level-up screen may open mid-fight",
                    static_cast<unsigned>(site));
                return false;
            }
            if (was != addr::kPlayerCombatCount)
                LOG_INFO("Level up: another plugin hooks its combat check too (%08X); ours passes on to it",
                    static_cast<unsigned>(was));
            g_combatCount = was;
        }
        hooked = 1;
        return true;
    }

    bool SetMineRules(TESObjectREFR* const* puppets, size_t count, bool friendGame)
    {
        for (size_t i = 0; i < kMaxPuppets; ++i)
            g_minePuppets[i].store(i < count ? puppets[i] : nullptr, std::memory_order_relaxed);
        g_mineFriendGame.store(friendGame, std::memory_order_relaxed);
        if (g_mineReacts)
            return true;
        static bool tried = false;
        if (tried)
            return false;
        tried = true;
        uintptr_t was = HookCall(addr::kMineReactsCall, reinterpret_cast<const void*>(&MineReactsHook));
        if (!was)
        {
            LOG_WARN("Mines: couldn't hook their check (%08X isn't a call); friends' characters will set them off",
                static_cast<unsigned>(addr::kMineReactsCall));
            return false;
        }
        g_mineReacts = was;
        if (was != addr::kMineReactsToTarget)
            LOG_INFO("Mines: another plugin hooks their check too (%08X); ours passes on to it", static_cast<unsigned>(was));
        return true;
    }

    namespace
    {
        uintptr_t g_makeOptions = 0;
        bool g_optionsMade = false;
        void (*g_onHost)() = nullptr;
        void (*g_onJoin)() = nullptr;
        void __cdecl HostClicked() { if (g_onHost) g_onHost(); }
        void __cdecl JoinClicked() { if (g_onJoin) g_onJoin(); }

        struct SimpleArray
        {
            void* vtable;
            uint8_t** items;
            uint32_t count;
        };

        void* MakeOption(const char* name, void (*clicked)(), uint32_t flags = 1)
        {
            void* option = reinterpret_cast<void* (__cdecl*)(size_t)>(addr::kFormHeapAllocate)(0x10);
            if (!option)
                return nullptr;
            using Init = void*(__thiscall*)(void*, const char*, void (*)(), uint32_t);
            reinterpret_cast<Init>(addr::kStartMenuOptionInit)(option, name, clicked, flags);
            using Append = int(__thiscall*)(void*, void**);
            reinterpret_cast<Append>(addr::kSimpleArrayAppend)(reinterpret_cast<void*>(addr::kStartMenuOptions), &option);
            return option;
        }

        void __cdecl MakeOptions()
        {
            reinterpret_cast<void(__cdecl*)()>(g_makeOptions)();
            g_optionsMade = true;
            auto* list = reinterpret_cast<SimpleArray*>(addr::kStartMenuOptions);
            size_t load = list->count;
            for (uint32_t i = 0; i < list->count; ++i)
            {
                uint8_t* o = list->items[i];
                const char* name = o ? *reinterpret_cast<const char**>(o + 4) : nullptr;
                uintptr_t clicked = o ? *reinterpret_cast<uintptr_t*>(o + 8) : 0;
                LOG_DEBUG("Main menu option %u: %s (flags %X, function %08X)", i, name ? name : "?",
                    o ? *reinterpret_cast<uint32_t*>(o + 0xC) : 0, static_cast<unsigned>(clicked));
                if (clicked == addr::kLoadOption)
                    load = i + 1;
            }
            uint32_t before = list->count;
            MakeOption("Host Co-op", &HostClicked);
            MakeOption("Join Co-op", &JoinClicked);
            if (list->count != before + 2)
                return LOG_WARN("Main menu: couldn't add Host and Join");
            for (uint32_t k = 0; k < 2 && load < before; ++k)
            {
                uint8_t* ours = list->items[before + k];
                std::memmove(&list->items[load + k + 1], &list->items[load + k], (before - load) * sizeof(uint8_t*));
                list->items[load + k] = ours;
            }
            LOG_INFO("Main menu: added Host Co-op and Join Co-op (after option %u of %u)",
                static_cast<unsigned>(load < before ? load : before), before);
        }
    }

    bool MainMenuMade() { return g_optionsMade; }

    bool AddCoopToMainMenu(void (*onHost)(), void (*onJoin)())
    {
        if (g_makeOptions)
            return true;
        g_onHost = onHost;
        g_onJoin = onJoin;
        g_makeOptions = HookCall(addr::kMakeStartMenuOptionsCall, reinterpret_cast<const void*>(&MakeOptions));
        if (g_makeOptions && g_makeOptions != addr::kMakeStartMenuOptions)
            LOG_INFO("Main menu: another plugin makes its options too (%08X); ours are added after",
                static_cast<unsigned>(g_makeOptions));
        return g_makeOptions != 0;
    }

    bool IsMerchant(TESObjectREFR* ref)
    {
        using GetByTypeFn = const void*(__thiscall*)(const void* list, uint8_t type);
        const void* extra = ref ? reinterpret_cast<GetByTypeFn>(addr::kExtraListGetByType)(&ref->extraDataList,
            layout::kExtraMerchantContainer) : nullptr;
        return extra && At<TESObjectREFR*>(extra, layout::kMerchantContainerRef);
    }

    bool RunWorldCommand(const net::WorldCommand& m, TESObjectREFR* friendPlayer)
    {
        TESForm* a = LookupForm(m.a);
        TESForm* b = LookupForm(m.b);
        TESObjectREFR* player = Player();
        if (!a || !b || !player)
            return false;
        switch (m.kind)
        {
        case net::WorldCommandKind::SetEnemy:
        case net::WorldCommandKind::SetAlly:
        {
            Script* s = m.kind == net::WorldCommandKind::SetEnemy ? g_setEnemy : g_setAlly;
            if (!s || a->typeID != kFormType_TESFaction || b->typeID != kFormType_TESFaction)
                return false;
            g_scripts->CallFunctionAlt(s, player, 4, a, b, static_cast<uint32_t>(m.c), static_cast<uint32_t>(m.d));
            return true;
        }
        case net::WorldCommandKind::AddFormToFormList:
            if (!g_addToList || a->typeID != kFormType_BGSListForm)
                return false;
            g_scripts->CallFunctionAlt(g_addToList, player, 2, a, b);
            return true;
        case net::WorldCommandKind::StartConversation:
        {
            auto* speaker = static_cast<TESObjectREFR*>(a);
            auto* target = static_cast<TESObjectREFR*>(b);
            TESForm* topic = m.c ? LookupForm(static_cast<uint32_t>(m.c)) : nullptr;
            if (!IsActor(speaker) || !IsActor(target) || speaker == player || target == player || IsDead(speaker) ||
                IsDead(target) || !speaker->parentCell || !target->parentCell || (m.c && !topic))
                return false;
            if (topic && g_startConversationTopic)
                g_scripts->CallFunctionAlt(g_startConversationTopic, speaker, 2, target, topic);
            else if (!topic && g_startConversation)
                g_scripts->CallFunctionAlt(g_startConversation, speaker, 1, target);
            else
                return false;
            return true;
        }
        case net::WorldCommandKind::PlayGroup:
        case net::WorldCommandKind::SetDestroyed:
        {
            auto* object = static_cast<TESObjectREFR*>(a);
            if (!a->GetIsReference() || IsActor(object) || m.c < 0)
                return false;
            if (m.kind == net::WorldCommandKind::SetDestroyed)
            {
                SetDestroyedFlag(object, m.c != 0);
                return true;
            }
            return m.c < net::kAnimGroupCount && PlayObjectGroup(object, static_cast<uint16_t>(m.c), m.d != 0);
        }
        case net::WorldCommandKind::SetScale:
        {
            if (!a->GetIsReference() || m.c <= 0 || m.c > 10000)
                return false;
            SetScaleOf(static_cast<TESObjectREFR*>(a), m.c / 1000.0f);
            return true;
        }
        case net::WorldCommandKind::SetRestrained:
        case net::WorldCommandKind::SetUnconscious:
        case net::WorldCommandKind::Resurrect:
        {
            auto* npc = static_cast<TESObjectREFR*>(a);
            bool resurrect = m.kind == net::WorldCommandKind::Resurrect;
            Script* s = resurrect ? g_sceneResurrect : m.kind == net::WorldCommandKind::SetRestrained ?
                g_sceneRestrained : g_sceneUnconscious;
            if (!s || !IsActor(npc) || npc == player || !npc->parentCell || (resurrect != IsDead(npc)))
                return false;
            g_scripts->CallFunctionAlt(s, npc, 1, static_cast<uint32_t>(m.c ? 1 : 0));
            return true;
        }
        case net::WorldCommandKind::KnockOver:
        {
            // tipped over in a friend's game
            auto* npc = static_cast<TESObjectREFR*>(a);
            if (!IsActor(npc) || npc == player || IsDead(npc) || KnockedState(npc) != 0 || !npc->parentCell)
                return false;
            KnockOver(npc);
            return true;
        }
        case net::WorldCommandKind::PlaceAtMe:
        {
            TESObjectREFR* at = m.a == net::kPlayerTarget ? friendPlayer :
                a->GetIsReference() ? static_cast<TESObjectREFR*>(a) : nullptr;
            bool actorBase = b->typeID == kFormType_TESNPC || b->typeID == kFormType_TESCreature ||
                b->typeID == kFormType_TESLevCreature || b->typeID == kFormType_TESLevCharacter;
            if (!g_scenePlace || !at || !at->parentCell || !actorBase || m.c < 1 || m.c > 8)
                return false;
            g_scripts->CallFunctionAlt(g_scenePlace, at, 2, b, static_cast<uint32_t>(m.c));
            LOG_INFO("Scripted: placed %d of %08X at %08X (%s), as a friend's script did", m.c, b->refID, at->refID,
                Name(at));
            return true;
        }
        case net::WorldCommandKind::StartCombat:
        {
            auto* npc = static_cast<TESObjectREFR*>(a);
            TESObjectREFR* target = m.b == net::kPlayerTarget ? friendPlayer : static_cast<TESObjectREFR*>(b);
            if (!g_sceneCombat || !IsActor(npc) || npc == player || IsDead(npc) || !npc->parentCell || !target ||
                !IsActor(target) || IsDead(target) || target == npc)
                return false;
            if (m.b == net::kPlayerTarget)
            {
                coop::Pose me, at;
                constexpr float kNear = 6000;
                bool hostThere = GetPose(player, me) && GetPose(npc, at) && me.space == at.space &&
                    (me.x - at.x) * (me.x - at.x) + (me.y - at.y) * (me.y - at.y) < kNear * kNear;
                if (hostThere)
                    target = player;
            }
            g_scripts->CallFunctionAlt(g_sceneCombat, npc, 1, target);
            LOG_INFO("Scripted: %08X starts a fight with %08X (%s)", npc->refID, target->refID, Name(target));
            return true;
        }
        case net::WorldCommandKind::Say:
        case net::WorldCommandKind::SayTo:
        case net::WorldCommandKind::AddScriptPackage:
        case net::WorldCommandKind::EvaluatePackage:
        {
            auto* npc = static_cast<TESObjectREFR*>(a);
            if (!IsActor(npc) || npc == player || IsDead(npc) || !npc->parentCell)
                return false;
            if (m.kind == net::WorldCommandKind::AddScriptPackage)
            {
                if (!g_sceneAddPackage || b->typeID != kFormType_TESPackage)
                    return false;
                g_scripts->CallFunctionAlt(g_sceneAddPackage, npc, 1, b);
                return true;
            }
            if (m.kind == net::WorldCommandKind::EvaluatePackage)
            {
                if (!g_sceneEvaluate)
                    return false;
                g_scripts->CallFunctionAlt(g_sceneEvaluate, npc, 0);
                return true;
            }
            TESForm* topic = LookupForm(static_cast<uint32_t>(m.c));
            if (!topic || topic->typeID != kFormType_TESTopic)
                return false;
            if (m.kind == net::WorldCommandKind::Say)
            {
                if (!g_sceneSay)
                    return false;
                g_scripts->CallFunctionAlt(g_sceneSay, npc, 2, topic, static_cast<uint32_t>(m.d));
                return true;
            }
            auto* target = static_cast<TESObjectREFR*>(b);
            if (!g_sceneSayTo || !IsActor(target) || target == player)
                return false;
            g_scripts->CallFunctionAlt(g_sceneSayTo, npc, 3, target, topic, static_cast<uint32_t>(m.d));
            return true;
        }
        }
        return false;
    }

    void SetOwner(TESObjectREFR* ref, uint32_t owner)
    {
        if (!ref)
            return;
        if (!owner && g_ownToPlayer)
            g_scripts->CallFunctionAlt(g_ownToPlayer, ref, 0);
        else if (TESForm* form = LookupForm(owner); form && g_ownToForm)
            g_scripts->CallFunctionAlt(g_ownToForm, ref, 1, form);
    }

    TESObjectREFR* CurrentSeat(TESObjectREFR* actor)
    {
        if (!actor || !IsActor(actor))
            return nullptr;
        auto* process = static_cast<Actor*>(actor)->baseProcess;
        if (!process || process->processLevel > 1)
            return nullptr;
        constexpr uintptr_t kGetCurrentFurniture = 0x008D8B80;
        return reinterpret_cast<TESObjectREFR*(__thiscall*)(void*)>(kGetCurrentFurniture)(process);
    }

    bool ReleaseSeat(TESObjectREFR* actor)
    {
        if (!actor || !IsActor(actor))
            return false;
        auto* process = static_cast<Actor*>(actor)->baseProcess;
        if (!process || process->processLevel > 1)
            return false;
        // Decomp: MiddleHighProcess +0x13D sit state, +0x140 furniture,
        // +0x144 marker index (0x7F none); ClearReservation 0x914B40, ClearFurnitureMarker 0x92C680 (thiscall);
        // TESObjectREFR::SetMarkerUsed 0x568020 / SetMarkerReserved 0x568150 (thiscall: index, bool), 30 markers
        auto* p = reinterpret_cast<uint8_t*>(process);
        auto* seat = *reinterpret_cast<TESObjectREFR**>(p + 0x140);
        uint8_t index = p[0x144];
        using ProcessFn = void(__thiscall*)(void*);
        using MarkerFn = void(__thiscall*)(TESObjectREFR*, uint32_t, bool);
        reinterpret_cast<ProcessFn>(0x00914B40)(process);
        reinterpret_cast<ProcessFn>(0x0092C680)(process);
        if (seat && index < 30 && LookupRef(seat->refID) == seat)
        {
            reinterpret_cast<MarkerFn>(0x00568020)(seat, index, false);
            reinterpret_cast<MarkerFn>(0x00568150)(seat, index, false);
        }
        p[0x13D] = 0;
        return seat != nullptr;
    }

    namespace
    {
        struct FurnitureMark { float x, y, z; uint16_t heading; uint8_t type, pad; };
        static_assert(sizeof(FurnitureMark) == 16, "FurnitureMark is 16 bytes");
        using MarkerFn = void(__thiscall*)(TESObjectREFR*, uint32_t, bool);
        using UsedFn = bool(__thiscall*)(TESObjectREFR*, uint32_t, bool);
        // TESObjectREFR::SetMarkerUsed / SetMarkerReserved / GetMarkerUsed
        constexpr uintptr_t kSetMarkerUsed = 0x00568020, kSetMarkerReserved = 0x00568150, kGetMarkerUsed = 0x00567F80;

        // free spots marked used that no actor here sits in
        int FreeStaleSpots(TESObjectREFR* seat)
        {
            const TESObjectCELL* cell = seat ? seat->parentCell : nullptr;
            if (!cell)
                return 0;
            uint32_t held = 0;
            for (auto* node = &cell->objectList.m_listHead; node; node = node->next)
            {
                TESObjectREFR* ref = node->data;
                if (!ref || !IsActor(ref) || CurrentSeat(ref) != seat)
                    continue;
                uint8_t index = reinterpret_cast<uint8_t*>(static_cast<Actor*>(ref)->baseProcess)[0x144];
                if (index < 30)
                    held |= 1u << index;
            }
            int freed = 0;
            for (uint32_t i = 0; i < 30; ++i)
            {
                if ((held & (1u << i)) || !reinterpret_cast<UsedFn>(kGetMarkerUsed)(seat, i, false))
                    continue;
                reinterpret_cast<MarkerFn>(kSetMarkerUsed)(seat, i, false);
                reinterpret_cast<MarkerFn>(kSetMarkerReserved)(seat, i, false);
                ++freed;
            }
            return freed;
        }
    }

    SeatState ReadSeat(TESObjectREFR* actor)
    {
        SeatState s;
        if (!actor || !IsActor(actor))
            return s;
        uint8_t sit = SitState(actor);
        TESObjectREFR* seat = sit ? CurrentSeat(actor) : nullptr;
        if (!seat)
            return s;
        uint8_t index = reinterpret_cast<uint8_t*>(static_cast<Actor*>(actor)->baseProcess)[0x144];
        // seats and beds only (TESFurniture::IsFurnitureSitMarker / SleepMarker); a use spot plays as an idle
        FurnitureMark mark{};
        if (index < 30 && reinterpret_cast<bool(__thiscall*)(TESObjectREFR*, int, FurnitureMark*)>(0x00568500)(seat, index,
            &mark) && !(mark.type < 10 || (mark.type >= 10 && mark.type <= 20) || mark.type == 26))
            return s;
        s.seat = seat->refID;
        s.index = index;
        s.phase = sit == 4 || sit == 9 ? net::NpcSeat::kSeated : sit == 5 || sit == 10 ? net::NpcSeat::kGettingUp :
            net::NpcSeat::kSittingDown;
        return s;
    }

    bool SitLikeHost(TESObjectREFR* actor, TESObjectREFR* seat, uint8_t index, bool instant, const char** why)
    {
        auto fail = [why](const char* reason) {
            if (why)
                *why = reason;
            return false;
        };
        if (!actor || !IsActor(actor) || actor == Player())
            return fail("not an NPC");
        if (!seat || !seat->baseForm || seat->baseForm->typeID != kFormType_TESFurniture)
            return fail("not furniture here");
        if (!Is3DLoaded(actor) || !Is3DLoaded(seat))
            return fail("not loaded");
        auto* process = static_cast<Actor*>(actor)->baseProcess;
        if (!process || process->processLevel > 1)
            return fail("no high process");
        if (IsTalking(actor))
            return fail("talking with a player");
        // TESObjectREFR::GetMarkerAtIndex (0x568500): the very spot the host's NPC took
        FurnitureMark mark{};
        if (index >= 30 || !reinterpret_cast<bool(__thiscall*)(TESObjectREFR*, int, FurnitureMark*)>(0x00568500)(seat,
            index, &mark))
            return fail("no such spot on it");
        if (CurrentSeat(actor))
            ReleaseSeat(actor);
        if (reinterpret_cast<UsedFn>(kGetMarkerUsed)(seat, index, true) &&
            (!FreeStaleSpots(seat) || reinterpret_cast<UsedFn>(kGetMarkerUsed)(seat, index, true)))
            return fail("someone else sits there");
        g_copySeat[actor->refID] = seat->refID;
        g_copySpot[actor->refID] = {seat->refID, index};
        // MiddleHighProcess::SetFurniture (0x915E50): getting up reads the spot from here
        reinterpret_cast<void(__thiscall*)(void*, TESObjectREFR*, uint8_t, FurnitureMark*)>(0x00915E50)(process, seat,
            index, &mark);
        if (instant)
        {
            // Actor::PutActorInChairBedQuick (0x88D2F0), as a cell load does; last argument: a bed (TESFurniture 0x509420)
            using PutFn = bool(__thiscall*)(TESObjectREFR*, TESObjectREFR*, FurnitureMark*, int, bool);
            bool bed = reinterpret_cast<bool(__thiscall*)(TESForm*)>(0x00509420)(seat->baseForm);
            if (reinterpret_cast<PutFn>(0x0088D2F0)(actor, seat, &mark, index, bed))
                return true;
            reinterpret_cast<MarkerFn>(kSetMarkerUsed)(seat, index, false);
            return fail("no sit animation for it");
        }
        // MiddleHighProcess::SitOrSleep turns it to the spot and plays the entry; StepSit runs it until seated
        return true;
    }

    void StepSit(TESObjectREFR* actor)
    {
        // a copy's own routine may not run SitOrSleep
        auto* process = actor && IsActor(actor) ? static_cast<Actor*>(actor)->baseProcess : nullptr;
        if (!process || process->processLevel > 1)
            return;
        auto* seat = *reinterpret_cast<TESObjectREFR**>(reinterpret_cast<uint8_t*>(process) + 0x140);
        auto it = g_copySeat.find(actor->refID);
        // not if its own routine already ran it this frame
        auto stepped = g_sitSteppedAt.find(actor->refID);
        if (stepped != g_sitSteppedAt.end() && GetTickCount() - stepped->second < 50)
            return;
        if (seat && it != g_copySeat.end() && it->second == seat->refID)
            reinterpret_cast<bool(__thiscall*)(void*, TESObjectREFR*)>(kSitOrSleep)(process, actor);
    }

    void GetOutOfSeatNow(TESObjectREFR* actor)
    {
        if (actor && IsActor(actor) && SitState(actor))
            reinterpret_cast<void(__thiscall*)(TESObjectREFR*)>(0x0088D640)(actor);   // Actor::GetOutofFurnitureQuick
    }

    void GetUpLikeHost(TESObjectREFR* actor)
    {
        if (!actor || !IsActor(actor) || !SitState(actor))
            return;
        // Actor::InitiateGetUpPackage; with no spot on record (0x7F at +0x144) it stands at once, so put it back first
        auto* process = static_cast<Actor*>(actor)->baseProcess;
        auto spot = g_copySpot.find(actor->refID);
        TESObjectREFR* seat = CurrentSeat(actor);
        if (!seat && spot != g_copySpot.end())
            seat = LookupRef(spot->second.first);
        if (process && process->processLevel <= 1 && reinterpret_cast<uint8_t*>(process)[0x144] == 0x7F && seat &&
            spot != g_copySpot.end() && spot->second.first == seat->refID)
        {
            FurnitureMark mark{};
            if (reinterpret_cast<bool(__thiscall*)(TESObjectREFR*, int, FurnitureMark*)>(0x00568500)(seat,
                spot->second.second, &mark))
            {
                reinterpret_cast<void(__thiscall*)(void*, TESObjectREFR*, uint8_t, FurnitureMark*)>(0x00915E50)(process,
                    seat, spot->second.second, &mark);
                LOG_DEBUG("NPCs: %08X had no seat spot on record; put back for its get-up", actor->refID);
            }
        }
        g_standingCopy = actor->refID;
        auto** vtable = *reinterpret_cast<void***>(actor);
        reinterpret_cast<void(__thiscall*)(TESObjectREFR*)>(vtable[0x106])(actor);
        g_standingCopy = 0;
    }

    bool IsPersistentRef(const TESObjectREFR* ref)
    {
        return ref && (ref->flags & layout::kRefPersistent) && (ref->refID >> 24) != 0xFF;
    }

    void Reset3D(TESObjectREFR* actor)
    {
        if (g_reset3D && actor)
            g_scripts->CallFunctionAlt(g_reset3D, actor, 0);
    }

    bool RerollTo(TESObjectREFR* actor, uint32_t pick)
    {
        TESForm* to = LookupForm(pick);
        void* extra = IsActor(actor) ? const_cast<void*>(ExtraOf(actor, layout::kExtraLeveledCreature)) : nullptr;
        if (!to || !extra || !actor->baseForm || to->typeID != actor->baseForm->typeID ||
            (to->typeID != layout::kFormTypeNpc && to->typeID != layout::kFormTypeCreature))
            return false;
        bool shown = IsEnabled(actor);
        if (shown)
            SetEnabled(actor, false);
        *reinterpret_cast<TESForm**>(static_cast<char*>(extra) + layout::kLeveledActorBase) = to;
        actor->baseForm = static_cast<TESBoundObject*>(to);
        if (shown)
            SetEnabled(actor, true);
        // rebuild the model from the new pick
        if (g_update3D && Is3DLoaded(actor))
            g_scripts->CallFunctionAlt(g_update3D, actor, 0);
        return true;
    }

    bool HealLimbs(TESObjectREFR* actor)
    {
        NVSEArrayVarInterface::Element result;
        return g_healLimbs && actor && g_scripts->CallFunction(g_healLimbs, actor, nullptr, &result, 0) &&
            result.GetNumber() != 0;
    }

    bool HasLootPreview()
    {
        return g_jamLootRefresh != nullptr;
    }

    void RefreshLootPreview(TESObjectREFR* container)
    {
        if (g_jamLootRefresh && container && container == CrosshairRef() && Player())
            g_scripts->CallFunctionAlt(g_jamLootRefresh, Player(), 0);
    }

    bool OffersRepair(TESObjectREFR* ref)
    {
        if (!ref || !IsActor(ref))
            return false;
        BaseInfo b = DescribeBase(ref);
        TESForm* base = LookupForm(b.leveledActor ? b.leveledActor : b.base);
        if (!base || (base->typeID != kFormType_TESNPC && base->typeID != kFormType_TESCreature))
            return false;
        constexpr uint32_t kServiceRepair = 0x00020000;
        return (static_cast<TESActorBase*>(base)->ai.buySellsAndServices & kServiceRepair) != 0;
    }

    bool ShowRepair(TESObjectREFR* npc)
    {
        if (!g_repairMenu || !npc)
            return false;
        g_scripts->CallFunctionAlt(g_repairMenu, npc, 0);
        return true;
    }

    bool ShowBarter(TESObjectREFR* merchant)
    {
        if (!g_barter || !merchant)
            return false;
        g_scripts->CallFunctionAlt(g_barter, merchant, 0);
        return true;
    }

    // the game's own refresh after an inventory change (Interface_UpdateInventory 0x00704AF0: Pip-Boy
    // inventory, barter or container menu, whichever is open)
    void RefreshItemMenus()
    {
        reinterpret_cast<void(__cdecl*)()>(0x00704AF0)();
    }

    void PutAway(TESObjectREFR* actor)
    {
        if (actor)
            SetEnabled(actor, false);
    }

    int GameDifficulty()
    {
        NVSEArrayVarInterface::Element result;
        if (!g_getDifficulty || !Player() || !g_scripts->CallFunction(g_getDifficulty, Player(), nullptr, &result, 0))
            return -1;
        int level = static_cast<int>(result.GetNumber());
        return level >= 0 && level <= 4 ? level : -1;
    }

    void SetGameDifficulty(int level)
    {
        if (g_setDifficulty && Player() && level >= 0 && level <= 4)
            g_scripts->CallFunctionAlt(g_setDifficulty, Player(), 1, static_cast<uint32_t>(level));
    }

    void CloseMenu()
    {
        if (g_closeMenu && Player())
            g_scripts->CallFunctionAlt(g_closeMenu, Player(), 0);
    }

    std::vector<EnableChange> TakeEnables()
    {
        return std::move(g_enables);
    }

    void SetEnabled(TESObjectREFR* ref, bool enabled)
    {
        Script* s = enabled ? g_enable : g_disable;
        if (!s || !ref)
            return;
        g_ownEnable = true;
        g_scripts->CallFunctionAlt(s, ref, 0);
        g_ownEnable = false;
    }

    bool IsEnabled(const TESObjectREFR* ref)
    {
        return ref && !(ref->flags & layout::kRefDisabled);
    }

    std::vector<std::tuple<uint32_t, uint32_t, uint32_t>> PlayerObjectives(size_t& targets)
    {
        std::vector<std::tuple<uint32_t, uint32_t, uint32_t>> out;
        targets = 0;
        TESObjectREFR* player = Player();
        if (!player)
            return out;
        ForEachIn(reinterpret_cast<char*>(player) + layout::kPlayerObjectives, [&](void* o)
        {
            const TESForm* quest = At<const TESForm*>(o, 0x10);
            out.emplace_back(quest ? quest->refID : 0, At<uint32_t>(o, layout::kObjectiveId),
                At<uint32_t>(o, layout::kObjectiveStatus));
        });
        ForEachIn(reinterpret_cast<char*>(player) + layout::kPlayerTargets, [&](void*) { ++targets; });
        return out;
    }

    uint32_t TrackedQuest()
    {
        TESObjectREFR* player = Player();
        TESForm* quest = player ? At<TESForm*>(player, layout::kPlayerActiveQuest) : nullptr;
        return quest ? quest->refID : 0;
    }

    void ItemsNear(std::vector<TESObjectREFR*>& out, float range, bool alsoFarInteriors)
    {
        RefsNear(ItemType, 0, out, range, alsoFarInteriors);
    }

    WorldItem ReadWorldItem(TESObjectREFR* ref)
    {
        WorldItem w;
        if (!ref || !ref->baseForm)
            return w;
        w.base = ref->baseForm->refID;
        w.flags = ref->flags;
        w.inCell = ref->parentCell != nullptr;
        w.x = ref->posX;
        w.y = ref->posY;
        w.z = ref->posZ;
        w.rx = std::remainder(ref->rotX, 6.2831853f);
        w.ry = std::remainder(ref->rotY, 6.2831853f);
        w.rz = std::remainder(ref->rotZ, 6.2831853f);
        if (const void* count = ExtraOf(ref, layout::kExtraCount))
            w.count = At<int16_t>(count, layout::kCountValue);
        return w;
    }

    TESObjectREFR* MerchantContainerOf(TESObjectREFR* merchant)
    {
        if (!merchant)
            return nullptr;
        const void* extra = ExtraOf(merchant, layout::kExtraMerchantContainer);
        return extra ? At<TESObjectREFR*>(extra, layout::kMerchantContainerRef) : nullptr;
    }

    TESObjectREFR* OpenContainer()
    {
        const void* menu = *reinterpret_cast<const void* const*>(addr::kContainerMenu);
        if (menu)
            return At<TESObjectREFR*>(menu, layout::kContainerMenuRef);
        const void* barter = *reinterpret_cast<const void* const*>(addr::kBarterMenu);
        return MerchantContainerOf(barter ? At<TESObjectREFR*>(barter, layout::kBarterMenuMerchant) : nullptr);
    }

    TESObjectREFR* CrosshairRef()
    {
        NVSEArrayVarInterface::Element result;
        if (!g_crosshair || !Player() || !g_scripts->CallFunction(g_crosshair, Player(), nullptr, &result, 0))
            return nullptr;
        TESForm* at = result.GetTESForm();
        return at ? LookupRef(at->refID) : nullptr;
    }

    bool Contents(TESObjectREFR* ref, std::vector<Item>& out)
    {
        out.clear();
        NVSEArrayVarInterface::Element result;
        if (!g_contents || !g_arrays || !ref || !g_scripts->CallFunction(g_contents, ref, nullptr, &result, 0))
            return false;
        auto* array = result.GetArray();
        if (!array)
            return false;
        uint32_t size = g_arrays->GetArraySize(array);
        if (size == static_cast<uint32_t>(-1) || size % 4 || size > 4 * kMaxItemKinds)
            return false;
        std::vector<NVSEArrayVarInterface::Element> elements(size);
        if (size && !g_arrays->GetElements(array, elements.data(), nullptr))
            return false;
        for (uint32_t i = 0; i < size; i += 4)
        {
            uint32_t id = elements[i].GetFormID();
            double count = elements[i + 1].GetNumber(), health = elements[i + 2].GetNumber(),
                mods = elements[i + 3].GetNumber();
            if (!id || count < 1)
                continue;
            Item item{id, static_cast<int32_t>(count), health >= 0 && health <= 100 ? static_cast<uint8_t>(health) :
                net::kNoCondition, mods >= 0 && mods <= 7 ? static_cast<uint8_t>(mods) : uint8_t(0)};
            auto same = std::find_if(out.begin(), out.end(), [&](const Item& o) {
                return o.id == item.id && o.health == item.health && o.mods == item.mods; });
            if (same != out.end())
                same->count += item.count;
            else
                out.push_back(item);
        }
        return out.size() <= kMaxItemKinds;
    }

    namespace
    {
        coop::InventoryGate g_gate;
        bool g_gateSaidNote = false;
        uint32_t g_gateNextClose = 0;
        uint32_t g_gateNextLog = 0, g_gateMade = 0, g_gateCloses = 0, g_gateRefused = 0;
        bool g_gateCloseTalk = false;

        bool ConversationOpen() { return *reinterpret_cast<const void* const*>(addr::kDialogMenu) != nullptr; }

        bool LootScreenOpen()
        {
            return *reinterpret_cast<const void* const*>(addr::kContainerMenu) ||
                *reinterpret_cast<const void* const*>(addr::kBarterMenu);
        }

        void CloseTalkUnderClosedScreen()
        {
            if (!g_gateCloseTalk || LootScreenOpen())
                return;
            g_gateCloseTalk = false;
            if (!ConversationOpen())
                return;
            CloseMenu();
            GiveBackOwnUseControls("a trade screen was closed on us");
            LOG_INFO("Inventory gate: closed the conversation the closed screen came out of too (its topics don't "
                "come back otherwise)%s", ConversationOpen() ? "; it's still up" : "");
        }

        void LookAtScreens()
        {
            TESObjectREFR* player = Player();
            bool open = player && LootScreenOpen();
            TESObjectREFR* box = open ? OpenContainer() : nullptr;
            const void* barter = open ? *reinterpret_cast<const void* const*>(addr::kBarterMenu) : nullptr;
            TESObjectREFR* merchant = barter ? At<TESObjectREFR*>(barter, layout::kBarterMenuMerchant) : nullptr;
            g_gate.Frame(open, {box ? RefId(box) : 0, merchant ? RefId(merchant) : 0, player ? RefId(player) : 0});
            if (!open)
                g_gateSaidNote = false;
        }
    }

    void UpdateInventoryGate(uint32_t now)
    {
        LookAtScreens();
        CloseTalkUnderClosedScreen();
        g_gateMade += static_cast<uint32_t>(g_gate.Flush());
        if (g_gate.TooMany())
            CloseScreenForChange("Your items need updating: the screen was closed");
        if (coop::IsDue(now, g_gateNextLog))
        {
            auto [kept, dropped] = g_gate.TakeCounts();
            if (g_gateNextLog && (kept || dropped || g_gateMade || g_gateCloses || g_gateRefused))
                LOG_INFO("Inventory gate: %u changes kept while a loot screen was open, %u made once it closed (%zu "
                    "waiting), %u screens closed for a change, %u refused, %u dropped", kept, g_gateMade,
                    g_gate.Waiting(), g_gateCloses, g_gateRefused, dropped);
            g_gateNextLog = now + 60000;
            g_gateMade = g_gateCloses = g_gateRefused = 0;
        }
    }

    bool InventoryBusy(TESObjectREFR* ref)
    {
        if (!ref)
            return false;
        LookAtScreens();
        return g_gate.Busy(RefId(ref));
    }

    bool RefusedByGate(TESObjectREFR* ref, const char* what)
    {
        if (!InventoryBusy(ref))
            return false;
        ++g_gateRefused;
        LOG_DEBUG("Inventory gate: %s on %08X refused (it's listed on the open loot screen)", what, RefId(ref));
        return true;
    }

    void WhenInventoryFree(TESObjectREFR* ref, std::function<void(TESObjectREFR*)> change)
    {
        if (!ref || !change)
            return;
        LookAtScreens();
        uint32_t id = RefId(ref);
        bool made = g_gate.Do(id, [id, change = std::move(change)] {
            if (TESObjectREFR* now = LookupRef(id))
                change(now);
        });
        if (!made)
            LOG_DEBUG("Inventory gate: a change to %08X waits for the loot screen to close (%zu waiting)", id,
                g_gate.Waiting());
    }

    void CloseScreenForChange(const char* note)
    {
        uint32_t now = GetTickCount();
        if (!LootScreenOpen() || !coop::IsDue(now, g_gateNextClose))
            return;
        g_gateNextClose = now + 500;
        g_gateCloseTalk = ConversationOpen();
        CloseMenu();
        CloseTalkUnderClosedScreen();
        if (g_gateSaidNote)
            return;
        g_gateSaidNote = true;
        ++g_gateCloses;
        LOG_INFO("Inventory gate: closed the open loot screen for a change to what it lists (%s)",
            note ? note : "no note");
        if (note)
            Notify(note);
    }

    void ForgetInventoryGate()
    {
        if (g_gate.Waiting())
            LOG_INFO("Inventory gate: %zu kept changes forgotten (a save is loading)", g_gate.Waiting());
        g_gate.Clear();
    }

    void ChangeItemNow(TESObjectREFR* ref, const net::ItemCount& kind)
    {
        TESForm* item = LookupForm(kind.item);
        if (!ref || !item || !kind.count)
            return;
        if (kind.health == net::kNoCondition || !g_changeKind)
        {
            if (g_addItem)
                g_scripts->CallFunctionAlt(g_addItem, ref, 2, item, static_cast<uint32_t>(kind.count));
        }
        else
            g_scripts->CallFunctionAlt(g_changeKind, ref, 4, item, static_cast<uint32_t>(kind.count),
                static_cast<uint32_t>(kind.health), static_cast<uint32_t>(kind.mods));
    }

    void ChangeItem(TESObjectREFR* ref, uint32_t itemId, int32_t delta)
    {
        ChangeItem(ref, net::ItemCount{itemId, delta, net::kNoCondition, 0});
    }

    void ChangeItem(TESObjectREFR* ref, const net::ItemCount& kind)
    {
        if (ref && kind.count && LookupForm(kind.item))
            WhenInventoryFree(ref, [kind](TESObjectREFR* now) { ChangeItemNow(now, kind); });
    }

    void Activate(TESObjectREFR* ref)
    {
        if (g_activate && ref)
            g_scripts->CallFunctionAlt(g_activate, ref, 0);
    }

    bool IsItem(uint32_t formId)
    {
        TESForm* form = LookupForm(formId);
        using IsInventoryTypeFn = bool(__cdecl*)(UInt32 formType);
        return form && reinterpret_cast<IsInventoryTypeFn>(addr::kIsInventoryObjectType)(form->typeID);
    }

    bool IsLootable(TESObjectREFR* ref)
    {
        if (!ref || !ref->baseForm)
            return false;
        return ref->baseForm->typeID == kFormType_TESObjectCONT || (IsActor(ref) && IsDead(ref));
    }

    bool StartingPosition(const TESObjectREFR* ref, float& x, float& y, float& z)
    {
        if (!ref || !g_startX || !g_startY || !g_startZ)
            return false;
        auto* r = const_cast<TESObjectREFR*>(ref);
        x = Number(g_startX, r);
        y = Number(g_startY, r);
        z = Number(g_startZ, r);
        return x != 0 || y != 0 || z != 0;
    }

    TESObjectREFR* TopEnableParent(TESObjectREFR* ref)
    {
        TESObjectREFR* top = nullptr;
        for (int depth = 0; ref && depth < 8; ++depth)
        {
            const void* extra = ExtraOf(ref, layout::kExtraEnableStateParent);
            TESObjectREFR* parent = extra ? At<TESObjectREFR*>(extra, layout::kEnableParentRef) : nullptr;
            if (!parent || parent == ref)
                break;
            top = ref = parent;
        }
        return top;
    }

    bool IsThere(const WorldItem& item)
    {
        return item.base && !(item.flags & (layout::kRefDeleted | layout::kRefDisabled));
    }

    Condition ItemCondition(TESObjectREFR* ref)
    {
        Condition c;
        NVSEArrayVarInterface::Element result;
        if (!g_itemCondition || !ref || !ref->baseForm || (ref->baseForm->typeID != kFormType_TESObjectWEAP &&
            ref->baseForm->typeID != kFormType_TESObjectARMO) ||
            !g_scripts->CallFunction(g_itemCondition, ref, nullptr, &result, 0))
            return c;
        int n = static_cast<int>(result.GetNumber());
        if (n >= 0 && n % 256 <= 100)
            c.health = static_cast<uint8_t>(n % 256);
        if (n >= 0 && n / 256 <= 7)
            c.mods = static_cast<uint8_t>(n / 256);
        return c;
    }

    namespace
    {
        struct PendingMods { uint32_t refId; uint8_t mods; uint32_t until; };
        std::vector<PendingMods> g_pendingMods;

        void SetWorldWeaponMods(TESObjectREFR* ref, uint8_t mods)
        {
            if (!ref || !ref->baseForm || ref->baseForm->typeID != kFormType_TESObjectWEAP)
                return;
            for (uint32_t slot = 0; slot < 3; ++slot)
                if (!At<const void*>(ref->baseForm, layout::kWeaponMods + 4 * slot))
                    mods &= ~(1u << slot);
            if (!mods)
                return;
            if (void* extra = ExtraOf(ref, layout::kExtraWeaponModFlags))
                *(static_cast<uint8_t*>(extra) + layout::kWeaponModFlagsValue) = mods;
            else
            {
                auto* made = static_cast<uint32_t*>(reinterpret_cast<void* (__cdecl*)(size_t)>(addr::kFormHeapAllocate)(
                    layout::kExtraWeaponModFlagsSize));
                if (!made)
                    return;
                made[0] = static_cast<uint32_t>(layout::kVtblExtraWeaponModFlags);
                made[1] = layout::kExtraWeaponModFlags;
                made[2] = 0;
                made[3] = 0;
                *(reinterpret_cast<uint8_t*>(made) + layout::kWeaponModFlagsValue) = mods;
                using AddFn = void*(__thiscall*)(void* list, void* extra);
                if (!reinterpret_cast<AddFn>(addr::kExtraListAdd)(&ref->extraDataList, made))
                    return;
            }
            if (g_update3D)
                g_scripts->CallFunctionAlt(g_update3D, ref, 0);
        }
    }

    TESObjectREFR* PlaceItem(uint32_t base, int count, float x, float y, float z, uint8_t health, uint8_t mods)
    {
        TESForm* form = LookupForm(base);
        NVSEArrayVarInterface::Element result;
        if (!g_placeItem || !Player() || !form || !IsItem(base) || count < 1 ||
            !g_scripts->CallFunction(g_placeItem, Player(), nullptr, &result, 6, form, static_cast<uint32_t>(count),
                FloatArg(x), FloatArg(y), FloatArg(z), static_cast<uint32_t>(health)))
            return nullptr;
        TESForm* made = result.GetTESForm();
        TESObjectREFR* ref = made ? LookupRef(made->refID) : nullptr;
        if (ref && mods && g_pendingMods.size() < 64)
            g_pendingMods.push_back({ref->refID, mods, GetTickCount() + 20000});
        return ref;
    }

    void ApplyPendingWeaponMods()
    {
        if (g_pendingMods.empty() || InLoadingScreen())
            return;
        uint32_t now = GetTickCount();
        for (auto it = g_pendingMods.begin(); it != g_pendingMods.end();)
        {
            TESObjectREFR* ref = LookupRef(it->refId);
            if (!ref || static_cast<int32_t>(now - it->until) > 0)
                it = g_pendingMods.erase(it);
            else if (Is3DLoaded(ref))
            {
                SetWorldWeaponMods(ref, it->mods);
                it = g_pendingMods.erase(it);
            }
            else
                ++it;
        }
    }

    void MoveItem(TESObjectREFR* ref, float x, float y, float z, float rx, float ry, float rz)
    {
        constexpr float kDegrees = 57.2957795f;
        if (g_moveItem && ref)
            g_scripts->CallFunctionAlt(g_moveItem, ref, 6, FloatArg(x), FloatArg(y), FloatArg(z), FloatArg(rx * kDegrees),
                FloatArg(ry * kDegrees), FloatArg(rz * kDegrees));
    }

    std::vector<uint32_t> Followers()
    {
        std::vector<uint32_t> out;
        NVSEArrayVarInterface::Element result;
        if (!g_followers || !g_arrays || !Player() || !g_scripts->CallFunction(g_followers, Player(), nullptr, &result, 0))
            return out;
        auto* array = result.GetArray();
        uint32_t size = array ? g_arrays->GetArraySize(array) : 0;
        if (size == static_cast<uint32_t>(-1) || size > 64)
            return out;
        std::vector<NVSEArrayVarInterface::Element> elements(size);
        if (size && !g_arrays->GetElements(array, elements.data(), nullptr))
            return out;
        for (const auto& e : elements)
            if (uint32_t id = e.GetFormID())
            {
                TESObjectREFR* ref = LookupRef(id);
                if (ref && ref->baseForm && std::find(g_standInBases.begin(), g_standInBases.end(),
                        ref->baseForm->refID) != g_standInBases.end())
                    continue;
                out.push_back(id);
            }
        return out;
    }

    namespace
    {
        std::vector<uint32_t> FormList(Script* script, TESObjectREFR* on)
        {
            std::vector<uint32_t> out;
            NVSEArrayVarInterface::Element result;
            if (!script || !g_arrays || !on || !g_scripts->CallFunction(script, on, nullptr, &result, 0))
                return out;
            auto* array = result.GetArray();
            uint32_t size = array ? g_arrays->GetArraySize(array) : 0;
            if (size == static_cast<uint32_t>(-1) || size > 64)
                return out;
            std::vector<NVSEArrayVarInterface::Element> elements(size);
            if (size && !g_arrays->GetElements(array, elements.data(), nullptr))
                return out;
            for (const auto& e : elements)
                if (uint32_t id = e.GetFormID())
                    out.push_back(id);
            return out;
        }

        uint32_t FormResult(Script* script, TESObjectREFR* on)
        {
            NVSEArrayVarInterface::Element result;
            if (!script || !on || !g_scripts->CallFunction(script, on, nullptr, &result, 0))
                return 0;
            TESForm* form = result.GetTESForm();
            return form ? form->refID : 0;
        }
    }

    std::vector<uint32_t> Teammates() { return FormList(g_teammates, Player()); }

    std::vector<uint32_t> ScriptedObjectsIn(uint32_t space, size_t max)
    {
        std::vector<uint32_t> out;
        TESObjectREFR* player = Player();
        const TESObjectCELL* cell = player ? player->parentCell : nullptr;
        if (cell && space != (cell->worldSpace ? cell->worldSpace->refID : cell->refID))
        {
            cell = nullptr;
            for (const TESObjectCELL* room : FarInteriorCells())
                if (room->refID == space)
                    cell = room;
        }
        if (!cell)
            return out;
        std::vector<std::pair<uint32_t, uint64_t>> vars;
        for (auto* node = &cell->objectList.m_listHead; node && out.size() < max; node = node->next)
        {
            TESObjectREFR* ref = node->data;
            if (!ref || !ref->baseForm || ref == player || IsActor(ref))
                continue;
            vars.clear();
            ReadRefVars(ref, vars);
            if (!vars.empty())
                out.push_back(ref->refID);
        }
        return out;
    }

    void SetPersistent(TESObjectREFR* ref, bool on)
    {
        if (g_setPersistent && ref)
            g_scripts->CallFunctionAlt(g_setPersistent, ref, 1, static_cast<uint32_t>(on ? 1 : 0));
    }

    bool IsDeleted(const TESObjectREFR* ref)
    {
        return ref && (ref->flags & 0x20) != 0;
    }

    bool FollowerSlots(int& humanoid, int& creature)
    {
        NVSEArrayVarInterface::Element result;
        if (!g_followerSlotsGet || !Player() || !g_scripts->CallFunction(g_followerSlotsGet, Player(), nullptr, &result, 0))
            return false;
        int both = static_cast<int>(result.GetNumber());
        humanoid = both >= 2 ? 1 : 0;
        creature = both & 1;
        return true;
    }

    void SetFollowerSlots(int humanoid, int creature)
    {
        if (g_followerSlotsSet && Player())
            g_scripts->CallFunctionAlt(g_followerSlotsSet, Player(), 2, FloatArg(static_cast<float>(humanoid)),
                FloatArg(static_cast<float>(creature)));
    }

    void SetCoopStateForMods(int role, const std::vector<TESObjectREFR*>& players)
    {
        TESObjectREFR* player = Player();
        if (!player || !g_auxRole || !g_auxPlayersClear || !g_auxPlayersAdd)
            return;
        g_scripts->CallFunctionAlt(g_auxRole, player, 1, FloatArg(static_cast<float>(role)));
        g_scripts->CallFunctionAlt(g_auxPlayersClear, player, 0);
        for (TESObjectREFR* who : players)
            if (who)
                g_scripts->CallFunctionAlt(g_auxPlayersAdd, player, 1, who);
    }

    bool IsWaiting(TESObjectREFR* ref) { return ref && Number(g_isWaiting, ref) != 0; }

    void SetWaiting(TESObjectREFR* ref, bool waiting)
    {
        if (g_setWaiting && ref)
            g_scripts->CallFunctionAlt(g_setWaiting, ref, 1, static_cast<uint32_t>(waiting ? 1 : 0));
        if (waiting && g_waitLeaveDay && ref)
            g_scripts->CallFunctionAlt(g_waitLeaveDay, ref, 0);
    }

    TESForm* FollowPackage(TESObjectREFR* target)
    {
        TESForm* original = LookupForm(ids::kDefaultFollowPlayerClose);
        NVSEArrayVarInterface::Element result;
        if (!g_followPackage || !original || !target || !Player() ||
            !g_scripts->CallFunction(g_followPackage, Player(), nullptr, &result, 2, original, target))
            return nullptr;
        return result.GetTESForm();
    }

    void GivePackage(TESObjectREFR* ref, TESForm* package)
    {
        if (g_givePackage && ref && package)
            g_scripts->CallFunctionAlt(g_givePackage, ref, 1, package);
    }

    void DropPackage(TESObjectREFR* ref)
    {
        if (g_dropPackage && ref)
            g_scripts->CallFunctionAlt(g_dropPackage, ref, 0);
    }

    uint32_t CurrentPackage(TESObjectREFR* ref) { return FormResult(g_currentPackage, ref); }

    bool InScenePackage(TESObjectREFR* actor)
    {
        // TESPackage type (+0x20): 0x0F dialogue, 0x1C the conversation package StartConversation gives
        TESForm* package = IsActor(actor) ? LookupForm(CurrentPackage(actor)) : nullptr;
        if (!package || package->typeID != kFormType_TESPackage)
            return false;
        uint8_t type = At<uint8_t>(package, 0x20);
        return type == 0x0F || type == 0x1C;
    }

    bool InCombat(TESObjectREFR* ref) { return ref && Number(g_inCombat, ref) != 0; }

    bool CompanionWheelOpen() { return Player() && Number(g_wheelOpen, Player()) != 0; }

    bool IsTeammate(TESObjectREFR* ref)
    {
        NVSEArrayVarInterface::Element result;
        return g_isTeammate && ref && IsActor(ref) && g_scripts->CallFunction(g_isTeammate, ref, nullptr, &result, 0) &&
            result.GetNumber() != 0;
    }

    // make our player let go of what they carry. Decomp: PlayerCharacter_ForcePhysicsGrabDrop 0x0095F6A0
    void LetGoOfGrab()
    {
        if (Player())
            reinterpret_cast<void(__thiscall*)(TESObjectREFR*)>(0x0095F6A0)(Player());
    }

    uint32_t GrabbedItem()
    {
        NVSEArrayVarInterface::Element result;
        if (!g_grabbed || !Player() || !g_scripts->CallFunction(g_grabbed, Player(), nullptr, &result, 0))
            return 0;
        TESForm* form = result.GetTESForm();
        return form ? form->refID : 0;
    }

    void RemoveWorldItem(TESObjectREFR* ref)
    {
        if (!ref)
            return;
        if ((ref->refID >> 24) == 0xFF)
            Remove(ref);
        else if (g_disable)
            g_scripts->CallFunctionAlt(g_disable, ref, 0);
    }

    std::vector<std::string> LoadedMods()
    {
        std::vector<std::string> mods;
        auto data = *reinterpret_cast<const uint8_t**>(addr::kDataHandler);
        if (!data)
            return mods;
        uint32_t count = *reinterpret_cast<const uint32_t*>(data + layout::kDataHandlerModCount);
        auto list = reinterpret_cast<const uint8_t* const*>(data + layout::kDataHandlerMods);
        for (uint32_t i = 0; i < count && i < 0xFF; ++i)
        {
            if (!list[i])
                return {};
            const char* name = reinterpret_cast<const char*>(list[i] + layout::kModFileName);
            mods.emplace_back(name, strnlen(name, 0x104));
        }
        return mods;
    }

    std::vector<std::string> LoadOrder()
    {
        std::vector<std::string> mods;
        NVSEArrayVarInterface::Element result;
        if (!g_loadOrder || !g_arrays || !Player() ||
            !g_scripts->CallFunction(g_loadOrder, Player(), nullptr, &result, 0) || !result.GetArray())
            return mods;
        uint32_t size = g_arrays->GetArraySize(result.GetArray());
        if (size == static_cast<uint32_t>(-1) || size > 255)
            return mods;
        std::vector<NVSEArrayVarInterface::Element> elements(size);
        if (size && !g_arrays->GetElements(result.GetArray(), elements.data(), nullptr))
            return mods;
        for (const auto& e : elements)
            mods.push_back(e.GetString() ? e.GetString() : "?");
        return mods;
    }

    void RefreshItemList()
    {
        if (g_refreshItems && Player())
            g_scripts->CallFunctionAlt(g_refreshItems, Player(), 0);
    }

    DoorInfo ReadDoor(TESObjectREFR* ref)
    {
        DoorInfo info;
        bool box = ref && ref->baseForm && ref->baseForm->typeID == kFormType_TESObjectCONT;
        if (!ref || !ref->baseForm || (ref->baseForm->typeID != kFormType_TESObjectDOOR && !box))
            return info;
        if (box)
            info.open = 3;
        else if (g_openState)
            info.open = static_cast<int>(Number(g_openState, ref));
        info.leadsAway = ExtraOf(ref, layout::kExtraTeleport) != nullptr;
        if (const void* lock = ExtraOf(ref, layout::kExtraLock))
        {
            auto* data = *reinterpret_cast<const uint8_t* const*>(static_cast<const char*>(lock) + layout::kLockData);
            if (data)
            {
                info.lockLevel = data[layout::kLockLevel];
                info.locked = (data[layout::kLockFlags] & layout::kLockLocked) != 0;
            }
        }
        return info;
    }

    void SetDoorOpen(TESObjectREFR* ref, bool open)
    {
        if (g_setOpen && ref)
            g_scripts->CallFunctionAlt(g_setOpen, ref, 1, static_cast<uint32_t>(open ? 1 : 0));
    }

    uint8_t PileKind(TESObjectREFR* actor)
    {
        if (!g_pileKind || !actor || !IsActor(actor))
            return 0;
        int kind = static_cast<int>(Number(g_pileKind, actor));
        return kind >= net::kPileGoo && kind <= net::kPileLast ? static_cast<uint8_t>(kind) : 0;
    }

    void MakePile(TESObjectREFR* actor, uint8_t kind)
    {
        if (g_compiled && g_makePile && actor && IsActor(actor) && kind >= net::kPileGoo && kind <= net::kPileLast)
            g_scripts->CallFunctionAlt(g_makePile, actor, 1, static_cast<uint32_t>(kind));
    }

    int GameSaysLocked(TESObjectREFR* ref)
    {
        return g_isLocked && ref ? static_cast<int>(Number(g_isLocked, ref)) : -1;
    }

    void SetDoorLocked(TESObjectREFR* ref, bool locked, int level)
    {
        if (g_lock && ref)
            g_scripts->CallFunctionAlt(g_lock, ref, 2, static_cast<uint32_t>(locked ? 1 : 0),
                static_cast<uint32_t>(level));
    }

    bool IsActor(const TESObjectREFR* ref)
    {
        return ref && (ref->typeID == kFormType_Character || ref->typeID == kFormType_Creature);
    }

    void NearbyActors(std::vector<TESObjectREFR*>& out)
    {
        out.clear();
        auto* manager = reinterpret_cast<const uint8_t*>(addr::kProcessManager);
        auto* objects = *reinterpret_cast<TESObjectREFR* const* const*>(manager + process::kManagerObjects);
        uint32_t capacity = *reinterpret_cast<const uint16_t*>(manager + process::kManagerCapacity);
        uint32_t used = *reinterpret_cast<const uint16_t*>(manager + process::kManagerObjectCount);
        uint32_t begin = *reinterpret_cast<const uint32_t*>(manager + process::kManagerBegin);
        uint32_t end = *reinterpret_cast<const uint32_t*>(manager + process::kManagerEnd);
        static uint32_t s_nextWarn = 0;
        if ((begin > end || end > used) && coop::IsDue(GetTickCount(), s_nextWarn))
        {
            s_nextWarn = GetTickCount() + 10000;
            LOG_WARN("Nearby actors list looks odd: slots %u to %u, %u in use, room for %u", begin, end, used,
                capacity);
        }
        if (!objects || begin > end || end > capacity)
            return;
        for (uint32_t i = begin; i < end; ++i)
            if (IsActor(objects[i]))
                out.push_back(objects[i]);
    }

    const char* Name(const TESObjectREFR* ref)
    {
        if (!IsActor(ref) || !ref->baseForm ||
            (ref->baseForm->typeID != kFormType_TESNPC && ref->baseForm->typeID != kFormType_TESCreature))
            return "";
        const char* name = static_cast<const TESActorBase*>(ref->baseForm)->fullName.name.m_data;
        return name ? name : "";
    }

    BaseInfo DescribeBase(TESObjectREFR* ref)
    {
        BaseInfo info;
        if (!ref || !ref->baseForm)
            return info;
        info.base = ref->baseForm->refID;
        info.baseType = ref->baseForm->typeID;
        if (!IsActor(ref))
            return info;
        const void* extra = ExtraOf(ref, layout::kExtraLeveledCreature);
        if (!extra)
            return info;
        auto form = [&](uint32_t offset)
        {
            return *reinterpret_cast<TESForm* const*>(static_cast<const char*>(extra) + offset);
        };
        if (TESForm* f = form(layout::kLeveledBaseForm))
        {
            info.leveledBase = f->refID;
            info.leveledBaseType = f->typeID;
        }
        if (TESForm* f = form(layout::kLeveledActorBase))
        {
            info.leveledActor = f->refID;
            info.leveledActorType = f->typeID;
        }
        return info;
    }

    float Health(TESObjectREFR* ref) { return Number(g_health, ref); }
    int PlayerLevel() { return g_level ? static_cast<int>(Number(g_level, Player())) : 0; }
    float MaxHealth(TESObjectREFR* ref) { return Number(g_maxHealth, ref); }

    float PlayerMedicine() { return g_medicine ? Number(g_medicine, Player()) : 0; }

    bool CastOnSelf(TESObjectREFR* ref, uint32_t formId)
    {
        TESForm* form = LookupForm(formId);
        if (!g_pcCast || !ref || !form)
            return false;
        g_scripts->CallFunctionAlt(g_pcCast, ref, 1, form);
        return true;
    }

    void ChangeHealth(TESObjectREFR* ref, float amount)
    {
        if (g_compiled && ref && amount != 0)
            g_scripts->CallFunctionAlt(g_changeHealth, ref, 1, FloatArg(amount));
    }

    void StopFighting(TESObjectREFR* ref)
    {
        if (g_compiled && ref)
            g_scripts->CallFunctionAlt(g_stopFighting, ref, 0);
    }

    namespace
    {
        bool SetBaseEssential(TESForm* form, bool on)
        {
            if (!form || form->typeID != kFormType_TESNPC)
                return false;
            UInt32& flags = static_cast<TESActorBase*>(form)->baseData.flags;
            if (((flags & layout::kActorBaseEssential) != 0) == on)
                return false;
            flags = on ? flags | layout::kActorBaseEssential : flags & ~layout::kActorBaseEssential;
            return true;
        }
    }

    void SetPlayerEssential(bool on)
    {
        if (SetBaseEssential(LookupForm(ids::kPlayerBase), on))
            LOG_INFO("Player %s", on ? "can be downed (essential)" : "is no longer essential");
    }

    void SetEssential(TESObjectREFR* ref, bool on)
    {
        if (ref && SetBaseEssential(ref->baseForm, on))
            LOG_DEBUG("Base %08X %s essential", ref->baseForm->refID, on ? "made" : "no longer");
    }

    void Kill(TESObjectREFR* ref, uint16_t limbs)
    {
        if (!g_compiled || !ref)
            return;
        if (!limbs)
            g_scripts->CallFunctionAlt(g_kill, ref, 1, static_cast<uint32_t>(-1));
        for (uint32_t i = 0; i < 15; ++i)
            if (limbs & (1u << i))
                g_scripts->CallFunctionAlt(g_kill, ref, 1, i);
    }

    void Unprotect(TESObjectREFR* ref)
    {
        if (g_compiled && g_unprotect && ref)
            g_scripts->CallFunctionAlt(g_unprotect, ref, 0);
    }

    void KillPlain(TESObjectREFR* ref)
    {
        if (g_compiled && g_killPlain && ref)
            g_scripts->CallFunctionAlt(g_killPlain, ref, 0);
    }

    bool AiThreadsRunning() { return *reinterpret_cast<const volatile uint8_t*>(addr::kAiThreadsRunning) != 0; }

    // which cut limbs were blown apart (ExtraDismemberedLimbs, extra type 0x5F: its entries at +0x24 / count
    // +0x28, each {limb index, exploded, ...})
    uint16_t ExplodedLimbs(TESObjectREFR* ref)
    {
        const uint8_t* extra = ref ? reinterpret_cast<const uint8_t*>(ref->extraDataList.GetByType(0x5F)) : nullptr;
        if (!extra)
            return 0;
        auto* const* entries = *reinterpret_cast<const uint8_t* const* const*>(extra + 0x24);
        uint32_t count = *reinterpret_cast<const uint32_t*>(extra + 0x28);
        uint16_t mask = 0;
        for (uint32_t i = 0; entries && i < count && i < 32; ++i)
            if (entries[i] && entries[i][0] < 15 && entries[i][1])
                mask |= static_cast<uint16_t>(1u << entries[i][0]);
        return mask;
    }

    uint16_t GoneLimbsMask(TESObjectREFR* ref)
    {
        const uint8_t* extra = ref ? reinterpret_cast<const uint8_t*>(ref->extraDataList.GetByType(0x5F)) : nullptr;
        return extra ? *reinterpret_cast<const uint16_t*>(extra + 0x0C) & 0x7FFF : 0;
    }

    const char* LimbNode(TESObjectREFR* actor, int limb)
    {
        if (!IsActor(actor) || limb < 0 || limb >= 15 || !actor->baseForm)
            return nullptr;
        void** vtbl = *reinterpret_cast<void***>(actor->baseForm);
        auto* parts = vtbl ? reinterpret_cast<uint8_t*(__thiscall*)(TESForm*)>(vtbl[0x180 / 4])(actor->baseForm) : nullptr;
        uint8_t* part = parts ? *reinterpret_cast<uint8_t**>(parts + 0x34 + 4 * limb) : nullptr;
        return part ? *reinterpret_cast<const char* const*>(part + 0x04) : nullptr;
    }

    namespace
    {
        std::map<uint32_t, uint32_t> g_lastCut;
    }

    bool CutRecently(const TESObjectREFR* actor, uint32_t ms)
    {
        auto it = actor ? g_lastCut.find(actor->refID) : g_lastCut.end();
        return it != g_lastCut.end() && GetTickCount() - it->second < ms;
    }

    // cut one limb (body part index 0..14) off a dead character, as the game does when it's shot off:
    // TESObjectREFR_SetDismembered (0x00572FC0) remembers it, Actor_DismemberLimb (0x008B52A0) takes it off. The part's
    // type comes from the body part data (actor base vtable +0x180; parts at +0x34; type byte +0x63).
    bool CutLimb(TESObjectREFR* actor, int limb, bool explode)
    {
        if (!IsActor(actor) || limb < 0 || limb >= 15 || !actor->baseForm || !actor->GetNiNode() || InLoadingScreen())
            return false;
        if ((GoneLimbsMask(actor) & (1u << limb)))
            return true;
        if (!static_cast<Actor*>(actor)->baseProcess)
            return false;
        void** vtbl = *reinterpret_cast<void***>(actor->baseForm);
        auto* parts = vtbl ? reinterpret_cast<uint8_t*(__thiscall*)(TESForm*)>(vtbl[0x180 / 4])(actor->baseForm) : nullptr;
        uint8_t* part = parts ? *reinterpret_cast<uint8_t**>(parts + 0x34 + 4 * limb) : nullptr;
        if (part && !(part[0x60] & 8))
            explode = false;
        if (!part || !(part[0x60] & 9))
            return false;
        int type = part[0x63];
        reinterpret_cast<void(__thiscall*)(TESObjectREFR*, int, int, int, int, uint8_t)>(0x00572FC0)(actor, limb, 0, 0,
            limb, explode ? 1 : 0);
        reinterpret_cast<void(__thiscall*)(TESObjectREFR*, int, int, bool, bool, bool, bool)>(0x008B52A0)(actor, type,
            limb, explode, false, true, false);
        if (g_lastCut.size() > 512)
            g_lastCut.clear();
        g_lastCut[actor->refID] = GetTickCount();
        return true;
    }

    uint16_t LimbsGone(TESObjectREFR* ref)
    {
        float mask = ref ? Number(g_limbsGone, ref) : 0;
        return mask > 0 && mask < 0x8000 ? static_cast<uint16_t>(mask) : 0;
    }

    void SetMaxHealth(TESObjectREFR* ref, float health)
    {
        if (g_compiled && g_setMaxHealth && ref && health > 0)
            g_scripts->CallFunctionAlt(g_setMaxHealth, ref, 1, FloatArg(health));
    }

    bool IsGeneric(TESObjectREFR* actor)
    {
        BaseInfo b = DescribeBase(actor);
        return net::IsMadeWhilePlaying(b.base) && b.leveledBase && !net::IsMadeWhilePlaying(b.leveledBase) &&
            (b.leveledBaseType == kFormType_TESNPC || b.leveledBaseType == kFormType_TESCreature ||
             b.leveledBaseType == kFormType_TESLevCharacter || b.leveledBaseType == kFormType_TESLevCreature);
    }

    int ThinAmmo(TESObjectREFR* body, int keptPercent)
    {
        NVSEArrayVarInterface::Element result;
        if (!g_compiled || !g_thinAmmo || !body || RefusedByGate(body, "ThinAmmo") ||
            !g_scripts->CallFunction(g_thinAmmo, body, nullptr, &result, 1, static_cast<uint32_t>(keptPercent)))
            return 0;
        return static_cast<int>(result.GetNumber());
    }

    TESObjectREFR* PlaceExtraEnemy(TESObjectREFR* like, TESObjectREFR* target)
    {
        BaseInfo b = DescribeBase(like);
        TESForm* base = b.leveledBase ? LookupForm(b.leveledBase) : nullptr;
        NVSEArrayVarInterface::Element result;
        if (!g_compiled || !g_placeExtra || !base || !target || !IsGeneric(like) ||
            !g_scripts->CallFunction(g_placeExtra, like, nullptr, &result, 2, base, target))
            return nullptr;
        TESForm* made = result.GetTESForm();
        return made ? LookupRef(made->refID) : nullptr;
    }

    namespace
    {
        std::map<uint32_t, uint32_t> g_heldTargets;
        SRWLOCK g_heldLock = SRWLOCK_INIT;
        std::atomic<int> g_heldCount{0};
        uint32_t HeldTargetOf(uint32_t actor)
        {
            if (g_heldCount.load(std::memory_order_relaxed) == 0)
                return 0;
            AcquireSRWLockShared(&g_heldLock);
            auto it = g_heldTargets.find(actor);
            uint32_t to = it == g_heldTargets.end() ? 0 : it->second;
            ReleaseSRWLockShared(&g_heldLock);
            return to;
        }

        constexpr uintptr_t kSelectActor = 0x00986C60;
        constexpr uintptr_t kCombatGroupAddTarget = 0x00986410;
        using AddTargetFn = bool(__thiscall*)(void*, TESObjectREFR*);
        using SelectActorFn = TESObjectREFR*(__thiscall*)(void*, TESObjectREFR*);
        TESObjectREFR* __fastcall SelectActorHook(void* group, void*, TESObjectREFR* actor)
        {
            TESObjectREFR* pick = reinterpret_cast<SelectActorFn>(kSelectActor)(group, actor);
            if (!actor)
                return pick;
            uint32_t held = HeldTargetOf(actor->refID);
            if (!held || (pick && pick->refID == held))
                return pick;
            TESObjectREFR* to = LookupRef(held);
            if (to && to->parentCell == actor->parentCell && Is3DLoaded(to) && !IsDead(to))
            {
                reinterpret_cast<AddTargetFn>(kCombatGroupAddTarget)(group, to);
                return to;
            }
            return pick;
        }
    }

    namespace
    {
        // an NPC held to a friend's character is hostile to it (Actor::IsHostileTo 0x8B06D0); trampoline over the
        // first 6 bytes (push ebp; mov ebp,esp; sub esp,24h)
        constexpr uintptr_t kIsHostileTo = 0x008B06D0;
        constexpr uint8_t kIsHostileToStart[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x24};
        using IsHostileToFn = bool(__thiscall*)(void*, TESObjectREFR*, int, int*, int);
        IsHostileToFn g_isHostileToOriginal = nullptr;
        bool __fastcall IsHostileToHook(TESObjectREFR* self, void*, TESObjectREFR* target, int force, int* relation,
            int noForce)
        {
            if (self && target)
            {
                uint32_t held = HeldTargetOf(self->refID);
                if (held && held == target->refID)
                {
                    if (relation)
                        *relation = 1;
                    return true;
                }
            }
            return g_isHostileToOriginal(self, target, force, relation, noForce);
        }

        bool HookIsHostileTo()
        {
            auto* p = reinterpret_cast<uint8_t*>(kIsHostileTo);
            if (std::memcmp(p, kIsHostileToStart, 6) != 0)
            {
                LOG_WARN("Threat: IsHostileTo doesn't start as expected (%02X %02X %02X); a friend's character isn't "
                    "fought", p[0], p[1], p[2]);
                return false;
            }
            auto* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE,
                PAGE_EXECUTE_READWRITE));
            if (!tramp)
                return false;
            std::memcpy(tramp, kIsHostileToStart, 6);
            tramp[6] = 0xE9;
            int32_t back = static_cast<int32_t>((kIsHostileTo + 6) - (reinterpret_cast<uintptr_t>(tramp) + 11));
            std::memcpy(tramp + 7, &back, 4);
            FlushInstructionCache(GetCurrentProcess(), tramp, 16);
            g_isHostileToOriginal = reinterpret_cast<IsHostileToFn>(tramp);
            DWORD old = 0;
            if (!VirtualProtect(p, 6, PAGE_EXECUTE_READWRITE, &old))
                return false;
            p[0] = 0xE9;
            int32_t to = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&IsHostileToHook) - (kIsHostileTo + 5));
            std::memcpy(p + 1, &to, 4);
            p[5] = 0x90;
            VirtualProtect(p, 6, old, &old);
            FlushInstructionCache(GetCurrentProcess(), p, 6);
            LOG_INFO("Threat: IsHostileTo hooked (an NPC held to a friend's character fights it)");
            return true;
        }
    }

    namespace
    {
        constexpr uintptr_t kDetectionConeCall = 0x008A1053;
        uintptr_t g_coneNext = 0;
        std::atomic<uint32_t> g_heldSeen{0};

        bool __cdecl HeldSeesTarget(TESObjectREFR* watcher, TESObjectREFR* target)
        {
            if (!watcher || !target || HeldTargetOf(watcher->refID) != target->refID)
                return false;
            if (g_heldSeen++ == 0)
                LOG_INFO("Threat: %08X sees %08X, a friend's character it's held to, wherever it faces", watcher->refID,
                    target->refID);
            return true;
        }

        __declspec(naked) void DetectionConeStub()
        {
            __asm {
                push ecx
                push dword ptr [ebp + 0x0C]
                push ecx
                call HeldSeesTarget
                add esp, 8
                pop ecx
                test al, al
                jz not_held
                ret 8
            not_held:
                jmp dword ptr [g_coneNext]
            }
        }

        void HookDetectionCone()
        {
            const uint8_t* at = reinterpret_cast<const uint8_t*>(kDetectionConeCall);
            const uint8_t before[6] = {0x8B, 0x8D, 0x68, 0xFF, 0xFF, 0xFF};
            if (std::memcmp(at - 6, before, 6) != 0 || at[0] != 0xE8)
            {
                LOG_WARN("Threat: the detection's view cone call isn't as expected; an NPC held to a friend's character "
                    "sees them only when facing them");
                return;
            }
            g_coneNext = HookCall(kDetectionConeCall, reinterpret_cast<const void*>(&DetectionConeStub));
            if (g_coneNext && g_coneNext != 0x0088C570)
                LOG_INFO("Threat: another plugin hooks the detection's view cone call too (%08X); ours passes on to it",
                    static_cast<unsigned>(g_coneNext));
        }
    }

    bool HookHeldTargets()
    {
        static bool s_done = false;
        if (s_done)
            return true;
        s_done = true;
        HookIsHostileTo();
        HookDetectionCone();
        auto callsPick = [](uintptr_t at) {
            if (*reinterpret_cast<const uint8_t*>(at) != 0xE8)
                return false;
            int32_t rel;
            std::memcpy(&rel, reinterpret_cast<const void*>(at + 1), 4);
            return at + 5 + rel == kSelectActor;
        };
        std::vector<uintptr_t> sites;
        for (uintptr_t at : {0x0097DF08u, 0x0097E6B7u, 0x0097F510u})
            if (callsPick(at))
                sites.push_back(at);
        if (sites.size() != 3)
        {
            sites.clear();
            for (uintptr_t at = 0x401000; at < 0x00FE0000 - 5; ++at)
                if (callsPick(at))
                    sites.push_back(at);
            for (uintptr_t site : sites)
                LOG_INFO("Threat: the combat target pick is called at %08X", static_cast<unsigned>(site));
        }
        if (sites.empty() || sites.size() > 3)
        {
            LOG_WARN("Threat: %zu calls to the combat target pick (expected 3); a friend's character isn't held as target",
                sites.size());
            return false;
        }
        for (uintptr_t site : sites)
        {
            auto* p = reinterpret_cast<uint8_t*>(site);
            DWORD old = 0;
            if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old))
                return false;
            int32_t ours = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&SelectActorHook) - (site + 5));
            std::memcpy(p + 1, &ours, 4);
            VirtualProtect(p, 5, old, &old);
            FlushInstructionCache(GetCurrentProcess(), p, 5);
        }
        LOG_INFO("Threat: the combat target pick hooked at %zu calls (a friend's character stays the target)", sites.size());
        return true;
    }

    void ClearForcedTargets()
    {
        AcquireSRWLockExclusive(&g_heldLock);
        g_heldTargets.clear();
        g_heldCount = 0;
        ReleaseSRWLockExclusive(&g_heldLock);
    }

    void ForceTarget(TESObjectREFR* actor, TESObjectREFR* target, bool restart)
    {
        if (actor)
        {
            AcquireSRWLockExclusive(&g_heldLock);
            if (target && target != Player())
                g_heldTargets[actor->refID] = target->refID;
            else
                g_heldTargets.erase(actor->refID);
            g_heldCount = static_cast<int>(g_heldTargets.size());
            ReleaseSRWLockExclusive(&g_heldLock);
        }
        coop::Pose me, at;
        bool lock = !restart && actor && target && (target == Player() || (GetPose(Player(), me) && GetPose(actor, at) &&
            me.space != at.space));
        if (g_compiled && g_forceTarget && actor)
            g_scripts->CallFunctionAlt(g_forceTarget, actor, 2, target, static_cast<uint32_t>(lock));
    }

    uint32_t CombatTarget(TESObjectREFR* ref)
    {
        NVSEArrayVarInterface::Element result;
        if (!g_compiled || !g_combatTarget || !ref || !g_scripts->CallFunction(g_combatTarget, ref, nullptr, &result, 0))
            return 0;
        TESForm* target = result.GetTESForm();
        return target ? target->refID : 0;
    }

    uint32_t PlayedIdle(TESObjectREFR* ref)
    {
        NVSEArrayVarInterface::Element result;
        if (!g_compiled || !g_playedIdle || !ref || !g_scripts->CallFunction(g_playedIdle, ref, nullptr, &result, 0))
            return 0;
        TESForm* idle = result.GetTESForm();
        return idle ? idle->refID : 0;
    }

    uint32_t ThirdPersonIdle(uint32_t idleId)
    {
        // a first-person idle (1stP_) is sent as its third-person twin (3rdP_), if there is one
        TESForm* idle = idleId ? LookupForm(idleId) : nullptr;
        auto fileOf = [](TESForm* f) -> std::string {
            const char* path = f && f->typeID == kFormType_TESIdleForm ? static_cast<TESIdleForm*>(f)->anim.nifPath.m_data : nullptr;
            std::string s = path ? path : "";
            size_t slash = s.find_last_of("\\/");
            if (slash != std::string::npos)
                s = s.substr(slash + 1);
            for (char& c : s)
                c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            return s;
        };
        std::string file = fileOf(idle);
        if (file.compare(0, 5, "1stp_") != 0)
            return idleId;
        static std::map<std::string, uint32_t> s_byFile;
        if (s_byFile.empty())
        {
            auto* forms = *reinterpret_cast<NiTPointerMap<TESForm>**>(addr::kFormMap);
            for (NiTPointerMap<TESForm>::Iterator it(forms); !it.Done(); it.Next())
                if (TESForm* f = it.Get(); f && f->typeID == kFormType_TESIdleForm)
                    s_byFile.emplace(fileOf(f), f->refID);
            LOG_INFO("Idles: %zu idles by animation file", s_byFile.size());
        }
        auto twin = s_byFile.find("3rdp_" + file.substr(5));
        if (twin == s_byFile.end())
            twin = s_byFile.find(file.substr(5));
        uint32_t found = twin != s_byFile.end() ? twin->second : 0;
        static std::map<uint32_t, uint32_t> s_said;
        if (s_said.emplace(idleId, found).second)
            LOG_INFO("Idles: our first-person %s (%08X) shows as %08X on our character elsewhere", file.c_str(), idleId,
                found);
        return found;
    }

    bool PlayIdle(TESObjectREFR* ref, uint32_t idleId)
    {
        TESForm* idle = LookupForm(idleId);
        if (!g_compiled || !g_playIdle || !ref || !idle || idle->typeID != kFormType_TESIdleForm)
            return false;
        if (*reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(idle) + layout::kIdleChildren))
        {
            static std::set<uint32_t> s_skipped;
            if (s_skipped.size() < 256 && s_skipped.insert(idleId).second)
                LOG_INFO("Idles: not playing %08X on copies (it has a list of children, which crashed JIP's PlayIdleEx)",
                    idleId);
            return false;
        }
        // not while its animation data is rebuilt (JIP PlayIdleEx crashes in Animation_SpecialIdleAuto)
        AnimData* anim = Is3DLoaded(ref) ? ref->GetAnimData() : nullptr;
        if (!anim || !Writable(reinterpret_cast<uint8_t*>(anim) + 4, 4) ||
            *reinterpret_cast<TESObjectREFR**>(reinterpret_cast<uint8_t*>(anim) + 4) != ref)
            return false;
        {
            std::lock_guard<std::mutex> lock(g_movedMx);
            auto it = g_movedAt.find(RefId(ref));
            if (it != g_movedAt.end())
            {
                if (GetTickCount() - it->second < 1500)
                    return false;
                g_movedAt.erase(it);
            }
        }
        g_scripts->CallFunctionAlt(g_playIdle, ref, 1, idle);
        return true;
    }

    void KillPlayer()
    {
        SetPlayerEssential(false);
        if (g_compiled && Player())
            g_scripts->CallFunctionAlt(g_kill, Player(), 1, static_cast<uint32_t>(-1));
    }

    void SetGhost(TESObjectREFR* ref, bool on)
    {
        if (g_compiled && ref)
            g_scripts->CallFunctionAlt(g_ghost, ref, 1, static_cast<uint32_t>(on ? 1 : 0));
    }

    bool IsGhost(TESObjectREFR* ref)
    {
        if (!IsActor(ref))
            return false;
        BaseProcess* process = static_cast<Actor*>(ref)->baseProcess;
        if (const void* cached = process ? At<const void*>(process, process::kCachedValues) : nullptr)
            return (At<uint32_t>(cached, process::kCachedFlags) & 0x10000000) != 0;
        return ExtraOf(ref, layout::kExtraGhost) !=
            nullptr;
    }

    void SetUnconscious(TESObjectREFR* ref, bool out)
    {
        if (g_compiled && ref)
            g_scripts->CallFunctionAlt(g_unconscious, ref, 1, static_cast<uint32_t>(out ? 1 : 0));
    }

    void WakeUp(TESObjectREFR* ref)
    {
        if (!IsKnockedOut(ref))
            return;
        SetUnconscious(ref, false);
        if (IsKnockedOut(ref))
        {
            LOG_DEBUG("SetUnconscious didn't wake them (life state %d); setting it to alive", LifeState(ref));
            static_cast<Actor*>(ref)->lifeState = 0;
        }
    }

    void SetPlayerControls(bool on)
    {
        if (g_compiled && Player())
            g_scripts->CallFunctionAlt(g_controls, Player(), 1, static_cast<uint32_t>(on ? 1 : 0));
    }

    int LifeState(const TESObjectREFR* ref)
    {
        return IsActor(ref) ? static_cast<int>(static_cast<const Actor*>(ref)->lifeState) : -1;
    }

    bool IsDead(const TESObjectREFR* ref)
    {
        int state = LifeState(ref);
        return state == static_cast<int>(layout::kLifeStateDying) || state == static_cast<int>(layout::kLifeStateDead);
    }

    bool IsKnockedOut(const TESObjectREFR* ref)
    {
        int state = LifeState(ref);
        return state == static_cast<int>(layout::kLifeStateUnconscious) ||
            state == static_cast<int>(layout::kLifeStateEssentialDown);
    }

    bool InLoadingScreen()
    {
        return g_loadingScreen && Player() && Number(g_loadingScreen, Player()) != 0;
    }

    bool InMenu()
    {
        return Number(g_menuMode, Player()) != 0;
    }

    bool IsKeyPressed(int key)
    {
        NVSEArrayVarInterface::Element result;
        if (!g_keyPressed || !Player() ||
            !g_scripts->CallFunction(g_keyPressed, Player(), nullptr, &result, 1, static_cast<uint32_t>(key)))
            return false;
        return result.GetNumber() != 0;
    }

    namespace
    {
        std::mutex g_chatMutex;
        coop::ChatDraft g_chatDraft;
        bool g_chatTyping = false;
        bool g_chatChanged = false;
        bool g_chatTalking = false;
        std::vector<std::string> g_chatSent;
        HWND g_gameWindow = nullptr;
        WNDPROC g_gameWndProc = nullptr;
        std::vector<int> g_chatKeysOff;
        bool g_entryTyping = false;
        coop::ChatDraft g_entryDraft;
        EntryState g_entryState = EntryState::None;
        bool g_chatHudMade = false;
        bool g_chatShown = false;
        int g_chatScroll = 0;

        LRESULT CALLBACK ChatWndProc(HWND window, UINT message, WPARAM w, LPARAM l)
        {
            if (message == WM_CHAR || message == WM_KEYDOWN || message == WM_KEYUP || message == WM_SYSCHAR)
            {
                std::lock_guard<std::mutex> lock(g_chatMutex);
                if (g_entryTyping)
                {
                    if (message == WM_CHAR)
                    {
                        coop::ChatDraft::Done done = g_entryDraft.Type(static_cast<unsigned char>(w));
                        if (done != coop::ChatDraft::Done::No)
                        {
                            g_entryTyping = false;
                            g_entryState = done == coop::ChatDraft::Done::Send ? EntryState::Done : EntryState::Cancelled;
                        }
                    }
                    return 0;
                }
                if (g_chatTyping)
                {
                    if (message == WM_KEYDOWN)
                    {
                        constexpr int kPage = 10;
                        if (w == VK_PRIOR)
                            g_chatScroll += kPage;
                        else if (w == VK_NEXT)
                            g_chatScroll -= kPage;
                        else if (w == VK_UP)
                            ++g_chatScroll;
                        else if (w == VK_DOWN)
                            --g_chatScroll;
                    }
                    if (message == WM_CHAR)
                    {
                        coop::ChatDraft::Done done = g_chatDraft.Type(static_cast<unsigned char>(w));
                        if (done == coop::ChatDraft::Done::Send)
                        {
                            std::string text = g_chatDraft.Take();
                            if (!text.empty() && g_chatSent.size() < 8)
                                g_chatSent.push_back(std::move(text));
                        }
                        if (done != coop::ChatDraft::Done::No)
                            g_chatTyping = false;
                        g_chatChanged = true;
                    }
                    return 0;
                }
            }
            return CallWindowProcA(g_gameWndProc, window, message, w, l);
        }

        BOOL CALLBACK FindGameWindow(HWND window, LPARAM)
        {
            DWORD process = 0;
            GetWindowThreadProcessId(window, &process);
            if (process != GetCurrentProcessId() || !IsWindowVisible(window) || GetWindow(window, GW_OWNER))
                return TRUE;
            g_gameWindow = window;
            return FALSE;
        }

        bool HookGameWindow()
        {
            if (g_gameWndProc)
                return true;
            EnumWindows(FindGameWindow, 0);
            if (!g_gameWindow)
                return false;
            g_gameWndProc = reinterpret_cast<WNDPROC>(
                SetWindowLongPtrA(g_gameWindow, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(ChatWndProc)));
            if (g_gameWndProc)
                LOG_INFO("Chat: typing goes through the game's window");
            return g_gameWndProc != nullptr;
        }

        void MakeChatHud()
        {
            NVSEArrayVarInterface::Element result;
            if (g_chatHudMade || !g_chatHud || !Player())
                return;
            static const char kLine[] =
                "<rect name=\"NVCoopChat\"><visible>0</visible>"
                "<text name=\"NVCoopChatText\">"
                "<x><copy src=\"screen()\" trait=\"width\"/><div>2</div></x><y>600</y>"
                "<font>1</font><justify>&center;</justify><wrapwidth>1100</wrapwidth>"
                "<systemcolor>1</systemcolor><string> </string></text></rect>";
            g_scripts->CallFunction(g_chatHud, Player(), nullptr, &result, 1, kLine);
            for (int slot = 0; slot < kChatAboveSlots; ++slot)
            {
                std::string xml = "<text name=\"NVCoopAbove" + std::to_string(slot) + "\"><visible>0</visible>"
                    "<user0>0.5</user0><user1>0.5</user1>"
                    "<x><copy src=\"screen()\" trait=\"width\"/><mul src=\"me()\" trait=\"user0\"/></x>"
                    "<y><copy src=\"screen()\" trait=\"height\"/><mul src=\"me()\" trait=\"user1\"/><sub>30</sub></y>"
                    "<font>1</font><justify>&center;</justify><wrapwidth>600</wrapwidth>"
                    "<systemcolor>1</systemcolor><string> </string></text>";
                g_scripts->CallFunction(g_chatHud, Player(), nullptr, &result, 1, xml.c_str());
            }
            static const char kRevive[] =
                "<text name=\"NVCoopRevive\"><visible>0</visible>"
                "<x><copy src=\"screen()\" trait=\"width\"/><div>2</div></x>"
                "<y><copy src=\"screen()\" trait=\"height\"/><mul>0.58</mul></y>"
                "<font>2</font><justify>&center;</justify><wrapwidth>900</wrapwidth>"
                "<systemcolor>1</systemcolor><string> </string></text>";
            g_scripts->CallFunction(g_chatHud, Player(), nullptr, &result, 1, kRevive);
            for (int slot = 0; slot < kTalkSlots; ++slot)
            {
                std::string n = std::to_string(slot);
                std::string text = "<locus>1</locus><y>24</y><alpha>0</alpha><font>3</font><justify>&left;</justify>"
                    "<wrapwidth>600</wrapwidth><brightness>-1</brightness><string> </string>";
                std::string xml = "<image name=\"NVCoopTalkBar" + n + "\"><visible>0</visible>"
                    "<filename>interface\\shared\\solid_black.dds</filename>"
                    "<x>22</x><y>24</y><depth>1</depth><width>616</width><height>20</height><zoom>-1</zoom>"
                    "<alpha>0</alpha></image>";
                g_scripts->CallFunction(g_chatHud, Player(), nullptr, &result, 1, xml.c_str());
                for (int e = 0; e < kTalkEdges; ++e)
                {
                    xml = "<text name=\"NVCoopTalkEdge" + n + "x" + std::to_string(e) + "\"><visible>0</visible>"
                        "<x>30</x><depth>2</depth>" + text + "<red>0</red><green>0</green><blue>0</blue></text>";
                    g_scripts->CallFunction(g_chatHud, Player(), nullptr, &result, 1, xml.c_str());
                }
                xml = "<text name=\"NVCoopTalk" + n + "\"><visible>0</visible><x>30</x><depth>3</depth>" + text +
                    "<systemcolor>1</systemcolor><red>255</red><green>255</green><blue>255</blue></text>";
                g_scripts->CallFunction(g_chatHud, Player(), nullptr, &result, 1, xml.c_str());
                xml = "<image name=\"NVCoopTalkLine" + n + "\"><visible>0</visible>"
                    "<filename>interface\\shared\\line\\glow_tip_line_horizontal.dds</filename>"
                    "<x>30</x><y>24</y><depth>4</depth><width>740</width><height>8</height><zoom>-1</zoom><alpha>0</alpha>"
                    "<brightness>-1</brightness><red>255</red><green>255</green><blue>255</blue></image>";
                g_scripts->CallFunction(g_chatHud, Player(), nullptr, &result, 1, xml.c_str());
            }
            for (int slot = 0; slot < kMarkSlots; ++slot)
            {
                std::string xml = "<text name=\"NVCoopMark" + std::to_string(slot) + "\"><visible>0</visible>"
                    "<user0>0.5</user0><user1>0.5</user1>"
                    "<x><copy src=\"screen()\" trait=\"width\"/><mul src=\"me()\" trait=\"user0\"/></x>"
                    "<y><copy src=\"screen()\" trait=\"height\"/><mul src=\"me()\" trait=\"user1\"/><sub>75</sub></y>"
                    "<font>2</font><justify>&center;</justify><wrapwidth>400</wrapwidth>"
                    "<systemcolor>1</systemcolor><string> </string></text>";
                g_scripts->CallFunction(g_chatHud, Player(), nullptr, &result, 1, xml.c_str());
            }
            for (int slot = 0; slot < coop::kPingSlots; ++slot)
            {
                std::string xml = "<text name=\"NVCoopPing" + std::to_string(slot) + "\"><visible>0</visible>"
                    "<user0>0.5</user0><user1>0.5</user1>"
                    "<x><copy src=\"screen()\" trait=\"width\"/><mul src=\"me()\" trait=\"user0\"/></x>"
                    "<y><copy src=\"screen()\" trait=\"height\"/><mul src=\"me()\" trait=\"user1\"/><add>16</add></y>"
                    "<font>2</font><justify>&center;</justify><wrapwidth>500</wrapwidth>"
                    "<systemcolor>1</systemcolor><string> </string></text>";
                g_scripts->CallFunction(g_chatHud, Player(), nullptr, &result, 1, xml.c_str());
                static const char* const kIconFiles[] = {"ping_spot", "ping_loot", "ping_tool", "ping_enemy", "ping_friend",
                    "ping_friend"};
                static_assert(std::size(kIconFiles) == static_cast<size_t>(net::PingKind::Count));
                for (int kind = 0; kind < static_cast<int>(net::PingKind::Count); ++kind)
                {
                    xml = "<image name=\"NVCoopPingIcon" + std::to_string(slot) + "x" + std::to_string(kind) + "\"><visible>0</visible>"
                        "<filename>interface\\nvcoop\\" + kIconFiles[kind] + ".dds</filename>"
                        "<user0>0.5</user0><user1>0.5</user1>"
                        "<x><copy src=\"screen()\" trait=\"width\"/><mul src=\"me()\" trait=\"user0\"/><sub>16</sub></x>"
                        "<y><copy src=\"screen()\" trait=\"height\"/><mul src=\"me()\" trait=\"user1\"/><sub>16</sub></y>"
                        "<width>32</width><height>32</height><zoom>-1</zoom><systemcolor>1</systemcolor></image>";
                    g_scripts->CallFunction(g_chatHud, Player(), nullptr, &result, 1, xml.c_str());
                }
            }
            for (int slot = 0; slot < kFeedSlots; ++slot)
            {
                std::string n = std::to_string(slot);
                std::string text = "<locus>1</locus><x>0</x><y>0</y><alpha>0</alpha><font>3</font><justify>4</justify>"
                    "<wrapwidth>769</wrapwidth><string> </string>";
                std::string xml = "<image name=\"NVCoopFeedBar" + n + "\"><visible>0</visible>"
                    "<filename>interface\\shared\\solid_black.dds</filename>"
                    "<x>0</x><y>0</y><depth>1</depth><width>516</width><height>20</height><zoom>-1</zoom>"
                    "<alpha>0</alpha></image>";
                g_scripts->CallFunction(g_chatHud, Player(), nullptr, &result, 1, xml.c_str());
                for (int e = 0; e < kFeedEdges; ++e)
                {
                    xml = "<text name=\"NVCoopFeedEdge" + n + "x" + std::to_string(e) + "\"><visible>0</visible>"
                        "<depth>2</depth>" + text + "<brightness>-1</brightness><red>0</red><green>0</green><blue>0</blue></text>";
                    g_scripts->CallFunction(g_chatHud, Player(), nullptr, &result, 1, xml.c_str());
                }
                xml = "<text name=\"NVCoopFeed" + n + "\"><visible>0</visible><depth>3</depth>" + text +
                    "<systemcolor>1</systemcolor></text>";
                g_scripts->CallFunction(g_chatHud, Player(), nullptr, &result, 1, xml.c_str());
                xml = "<image name=\"NVCoopFeedLine" + n + "\"><visible>0</visible>"
                    "<filename>interface\\shared\\line\\glow_tip_line_horizontal.dds</filename>"
                    "<x>0</x><y>0</y><depth>4</depth><width>616</width><height>8</height><zoom>-1</zoom><alpha>0</alpha>"
                    "<brightness>-1</brightness><red>255</red><green>255</green><blue>255</blue></image>";
                g_scripts->CallFunction(g_chatHud, Player(), nullptr, &result, 1, xml.c_str());
            }
            g_chatHudMade = true;
        }

        struct ChatAbove
        {
            uint32_t who = 0;
            std::string text;
            uint32_t until = 0;
            bool changed = false;
            bool shown = false;
        };
        ChatAbove g_above[kChatAboveSlots];

        void ShowChatLine(const std::string& text, bool show)
        {
            NVSEArrayVarInterface::Element result;
            MakeChatHud();
            if (g_chatShow && Player())
                g_scripts->CallFunction(g_chatShow, Player(), nullptr, &result, 2, text.empty() ? " " : text.c_str(),
                    static_cast<uint32_t>(show ? 1 : 0));
        }

        void KeepKeysFromGame(bool keep)
        {
            NVSEArrayVarInterface::Element result;
            if (!g_keyDisabled || !g_disableKey || !Player())
                return;
            if (keep)
            {
                for (int key = 1; key < 264; ++key)
                    if (g_scripts->CallFunction(g_keyDisabled, Player(), nullptr, &result, 1, static_cast<uint32_t>(key)) &&
                        result.GetNumber() == 0)
                    {
                        g_scripts->CallFunction(g_disableKey, Player(), nullptr, nullptr, 2, static_cast<uint32_t>(key), 1u);
                        g_chatKeysOff.push_back(key);
                    }
            }
            else
            {
                for (int key : g_chatKeysOff)
                    g_scripts->CallFunction(g_disableKey, Player(), nullptr, nullptr, 2, static_cast<uint32_t>(key), 0u);
                g_chatKeysOff.clear();
            }
        }
    }

    bool StartTextEntry()
    {
        if (!HookGameWindow())
            return false;
        {
            std::lock_guard<std::mutex> lock(g_chatMutex);
            if (g_chatTyping)
                return false;
            g_entryDraft = coop::ChatDraft();
            g_entryTyping = true;
            g_entryState = EntryState::Typing;
        }
        if (g_chatKeysOff.empty())
            KeepKeysFromGame(true);
        return true;
    }

    void StopTextEntry()
    {
        bool chat;
        {
            std::lock_guard<std::mutex> lock(g_chatMutex);
            g_entryTyping = false;
            g_entryDraft = coop::ChatDraft();
            g_entryState = EntryState::None;
            chat = g_chatTyping;
        }
        if (!chat && !g_chatKeysOff.empty())
            KeepKeysFromGame(false);
    }

    EntryState TextEntryState()
    {
        std::lock_guard<std::mutex> lock(g_chatMutex);
        return g_entryState;
    }

    size_t TextEntryLength()
    {
        std::lock_guard<std::mutex> lock(g_chatMutex);
        return g_entryDraft.Text().size();
    }

    std::string TakeTextEntry()
    {
        std::string text;
        {
            std::lock_guard<std::mutex> lock(g_chatMutex);
            if (g_entryState == EntryState::Done)
                text = g_entryDraft.Take();
        }
        StopTextEntry();
        return text;
    }

    void TypeIntoEntry(const std::string& text)
    {
        std::lock_guard<std::mutex> lock(g_chatMutex);
        if (!g_entryTyping)
            return;
        for (char c : text)
            g_entryDraft.Type(static_cast<unsigned char>(c));
        g_entryTyping = false;
        g_entryState = EntryState::Done;
    }

    bool OpenChat()
    {
        if (!HookGameWindow())
            return false;
        std::lock_guard<std::mutex> lock(g_chatMutex);
        g_chatTyping = true;
        g_chatChanged = true;
        return true;
    }

    bool SetMouth(TESObjectREFR* actor, float opening)
    {
        if (!IsActor(actor))
            return false;
        auto* face = reinterpret_cast<uint8_t*(__thiscall*)(TESObjectREFR*)>(addr::kActorFaceAnimData)(actor);
        if (!face)
            return false;
        bool set = false;
        for (int group : {0x4C, 0xC8, 0xDC})
        {
            uint8_t* keyframes = face + group;
            auto* values = *reinterpret_cast<float**>(keyframes + 0x0C);
            uint32_t count = *reinterpret_cast<uint32_t*>(keyframes + 0x10);
            if (!values || count != 16)
                continue;
            values[1] = opening;
            set = true;
        }
        return set;
    }

    int QuestStage(uint32_t quest)
    {
        NVSEArrayVarInterface::Element result;
        TESForm* form = LookupForm(quest);
        if (!g_questStage || !form || !Player() ||
            !g_scripts->CallFunction(g_questStage, Player(), nullptr, &result, 1, form))
            return -1;
        return static_cast<int>(result.GetNumber());
    }

    void HoldTutorial(bool hold)
    {
        if (g_tutorialTimer && Player())
            g_scripts->CallFunctionAlt(g_tutorialTimer, Player(), 1, hold ? 0u : 1u);
    }

    bool LeaveTutorial()
    {
        using namespace ids;
        TESForm* forms[] = {LookupForm(kTutorialQuest), LookupForm(kSunnyQuest), LookupForm(kDocsDoor),
            LookupForm(kPipBoy), LookupForm(kPipBoyGlove), LookupForm(kVaultSuit21), LookupForm(kCourierNote)};
        for (TESForm* f : forms)
            if (!f)
                return false;
        if (!g_leaveTutorial || !Player())
            return false;
        g_scripts->CallFunction(g_leaveTutorial, Player(), nullptr, nullptr, 7, forms[0], forms[1], forms[2], forms[3],
            forms[4], forms[5], forms[6]);
        RemoveTutorialFades();
        return true;
    }

    void RemoveTutorialFades()
    {
        for (uint32_t fade : ids::kTutorialFades)
        {
            char line[64];
            std::snprintf(line, sizeof(line), "RemoveImageSpaceModifier %08X", fade);
            RunConsoleLine(line);
        }
    }

    bool ActivateByPlayer(uint32_t ref, bool moveHereFirst)
    {
        TESForm* what = LookupForm(ref);
        if (!what || !g_activateBy || !Player())
            return false;
        g_scripts->CallFunction(g_activateBy, Player(), nullptr, nullptr, 2, what, moveHereFirst ? 1u : 0u);
        return true;
    }

    bool GiveStarterGear()
    {
        using namespace ids;
        uint32_t ids[] = {kStimpak, kCaps, kLockpick, k9mmPistol, k9mmAmmo, kLaserPistol, kEnergyCells, kDynamite,
            kStraightRazor, kBoxingGloves};
        TESForm* f[10];
        for (int i = 0; i < 10; ++i)
            if (!(f[i] = LookupForm(ids[i])))
                return false;
        if (!g_starterGear || !Player())
            return false;
        g_scripts->CallFunction(g_starterGear, Player(), nullptr, nullptr, 10, f[0], f[1], f[2], f[3], f[4], f[5], f[6],
            f[7], f[8], f[9]);
        return true;
    }

    namespace
    {
        struct Tuned { const char* name; float original = 0; bool read = false; };
        Tuned g_tuned[] = {{"fDiffMultHPToPCVE"}, {"fDiffMultHPToPCE"}, {"fDiffMultHPToPCN"}, {"fDiffMultHPToPCH"},
            {"fDiffMultHPToPCVH"}, {"fDiffMultHPByPCVE"}, {"fDiffMultHPByPCE"}, {"fDiffMultHPByPCN"}, {"fDiffMultHPByPCH"},
            {"fDiffMultHPByPCVH"}, {"fAVDCarryWeightsBase"},
            {"iXPRewardKillOpponentVeryEasy"}, {"iXPRewardKillOpponentEasy"}, {"iXPRewardKillOpponentAverage"},
            {"iXPRewardKillOpponentHard"}, {"iXPRewardKillOpponentVeryHard"}, {"iXPRewardKillNPCVeryEasy"},
            {"iXPRewardKillNPCEasy"}, {"iXPRewardKillNPCAverage"}, {"iXPRewardKillNPCHard"}, {"iXPRewardKillNPCVeryHard"}};
        struct TunedEffect { uint32_t item; int magnitude = -1, duration = -1; };
        TunedEffect g_tunedEffects[] = {{ids::kStimpak}, {ids::kSuperStimpak}};

        struct PartMult { TESForm* list; int part; float original; };
        std::vector<PartMult> g_partMults;
        bool g_partsRead = false;

        float BodyPartMult(TESForm* list, int part, float value)
        {
            NVSEArrayVarInterface::Element result;
            if (!g_bodyPartMult || !Player() || !g_scripts->CallFunction(g_bodyPartMult, Player(), nullptr, &result, 3,
                    list, static_cast<uint32_t>(part), *reinterpret_cast<uint32_t*>(&value)))
                return -1;
            return static_cast<float>(result.GetNumber());
        }

        void ReadBodyParts()
        {
            g_partsRead = true;
            NVSEArrayVarInterface::Element result;
            if (!g_bodyPartLists || !g_arrays || !Player() ||
                !g_scripts->CallFunction(g_bodyPartLists, Player(), nullptr, &result, 0) || !result.GetArray())
                return;
            uint32_t size = g_arrays->GetArraySize(result.GetArray());
            if (size == static_cast<uint32_t>(-1) || size > 4096)
                return;
            std::vector<NVSEArrayVarInterface::Element> lists(size);
            if (size && !g_arrays->GetElements(result.GetArray(), lists.data(), nullptr))
                return;
            for (const auto& e : lists)
                if (TESForm* list = e.GetTESForm())
                    for (int part = 1; part <= 12; ++part)
                    {
                        float mult = BodyPartMult(list, part, -1);
                        if (mult > 0)
                            g_partMults.push_back({list, part, mult});
                    }
            LOG_INFO("Balance: %u body part lists, %zu parts' damage read", size, g_partMults.size());
        }

        std::vector<TESForm*> LoadedOfType(uint8_t type)
        {
            std::vector<TESForm*> out;
            NVSEArrayVarInterface::Element result;
            if (!g_loadedOfType || !g_arrays || !Player() || !g_scripts->CallFunction(g_loadedOfType, Player(), nullptr,
                    &result, 1, static_cast<uint32_t>(type)) || !result.GetArray())
                return out;
            uint32_t size = g_arrays->GetArraySize(result.GetArray());
            if (size == static_cast<uint32_t>(-1) || size > 200000)
                return out;
            std::vector<NVSEArrayVarInterface::Element> forms(size);
            if (size && !g_arrays->GetElements(result.GetArray(), forms.data(), nullptr))
                return out;
            for (const auto& e : forms)
                if (TESForm* form = e.GetTESForm(); form && form->typeID == type)
                    out.push_back(form);
            return out;
        }

        struct ArmorDR { TESForm* armor; uint16_t original; bool heavy; };
        std::vector<ArmorDR> g_armors;
        struct SupplyList { TESForm* list; uint8_t original; };
        std::vector<SupplyList> g_supplyLists;
        std::vector<SupplyList> g_boxLists;
        struct AmmoValue { TESForm* ammo; uint32_t original; };
        std::vector<AmmoValue> g_ammoValues;
        struct AmmoCount { uint8_t* count; int32_t original; bool wide; };
        std::vector<AmmoCount> g_ammoCounts;
        bool g_armorAndLootRead = false;
        struct StyleWas { TESForm* style; float coverRadius, takeCover; uint8_t sideStep; uint16_t flags; };
        std::vector<StyleWas> g_styles;

        void ReadArmorAndLoot()
        {
            g_armorAndLootRead = true;
            int light = 0, checked = 0, differ = 0;
            for (TESForm* armor : LoadedOfType(layout::kFormTypeArmor))
            {
                uint32_t flags = At<uint32_t>(armor, layout::kArmorBipedFlags);
                uint16_t dr = At<uint16_t>(armor, layout::kArmorRating);
                if (checked < 20 && g_armorDR)
                {
                    NVSEArrayVarInterface::Element result;
                    if (g_scripts->CallFunction(g_armorDR, Player(), nullptr, &result, 1, armor))
                    {
                        ++checked;
                        differ += static_cast<int>(result.GetNumber()) != dr;
                    }
                }
                if (flags & (layout::kArmorMedium | layout::kArmorHeavy))
                    g_armors.push_back({armor, dr, (flags & layout::kArmorHeavy) != 0});
                else
                    ++light;
            }
            int food = 0, medicine = 0;
            for (TESForm* style : LoadedOfType(layout::kFormTypeCombatStyle))
                g_styles.push_back({style, At<float>(style, layout::kStyleCoverRadius),
                    At<float>(style, layout::kStyleTakeCover), At<uint8_t>(style, layout::kStyleSideStep),
                    At<uint16_t>(style, layout::kStyleFlags)});
            auto forEachNode = [](const uint8_t* node, auto&& use) {
                for (int n = 0; node && n < 1000; node = *reinterpret_cast<const uint8_t* const*>(node + 4), ++n)
                {
                    const uint8_t* data = *reinterpret_cast<const uint8_t* const*>(node);
                    if (!data)
                        break;
                    use(data);
                }
            };
            std::set<const TESForm*> boxLists, kitLists;
            std::function<void(const TESForm*, std::set<const TESForm*>&)> follow =
                [&](const TESForm* list, std::set<const TESForm*>& into) {
                    if (!list || list->typeID != layout::kFormTypeLevItem || !into.insert(list).second)
                        return;
                    forEachNode(reinterpret_cast<const uint8_t*>(list) + layout::kLevListEntries, [&](const uint8_t* e) {
                        follow(*reinterpret_cast<const TESForm* const*>(e), into);
                    });
                };
            auto itemsOf = [&](uint8_t type, uint32_t offset, std::set<const TESForm*>& into) {
                for (TESForm* holder : LoadedOfType(type))
                    forEachNode(reinterpret_cast<const uint8_t*>(holder) + offset, [&](const uint8_t* e) {
                        follow(*reinterpret_cast<const TESForm* const*>(e + 4), into);
                    });
            };
            itemsOf(layout::kFormTypeContainer, layout::kContainerItemsOfBox, boxLists);
            itemsOf(layout::kFormTypeNpc, layout::kContainerItemsOfActor, kitLists);
            itemsOf(layout::kFormTypeCreature, layout::kContainerItemsOfActor, kitLists);
            for (TESForm* list : LoadedOfType(layout::kFormTypeLevItem))
            {
                if (boxLists.count(list) && !kitLists.count(list))
                {
                    g_boxLists.push_back({list, At<uint8_t>(list, layout::kLevListChanceNone)});
                    continue;
                }
                bool supplies = false, other = false;
                int entries = 0;
                for (auto* node = reinterpret_cast<const uint8_t*>(list) + layout::kLevListEntries; node && entries < 1000;
                     node = *reinterpret_cast<const uint8_t* const*>(node + 4), ++entries)
                {
                    const uint8_t* entry = *reinterpret_cast<const uint8_t* const*>(node);
                    if (!entry)
                        break;
                    const TESForm* item = *reinterpret_cast<const TESForm* const*>(entry);
                    uint8_t kind = item && item->typeID == layout::kFormTypeAlchemy ?
                        At<uint8_t>(item, layout::kAlchFlags) & (layout::kAlchFood | layout::kAlchMedicine) : 0;
                    food += (kind & layout::kAlchFood) != 0;
                    medicine += (kind & layout::kAlchMedicine) != 0;
                    (kind ? supplies : other) = true;
                }
                if (supplies && !other)
                    g_supplyLists.push_back({list, At<uint8_t>(list, layout::kLevListChanceNone)});
            }
            int ammoChecked = 0, ammoDiffer = 0;
            for (TESForm* ammo : LoadedOfType(layout::kFormTypeAmmo))
            {
                uint32_t value = At<uint32_t>(ammo, layout::kAmmoValue);
                if (ammoChecked < 20 && g_itemValue)
                {
                    NVSEArrayVarInterface::Element result;
                    if (g_scripts->CallFunction(g_itemValue, Player(), nullptr, &result, 1, ammo))
                    {
                        ++ammoChecked;
                        ammoDiffer += static_cast<uint32_t>(result.GetNumber()) != value;
                    }
                }
                g_ammoValues.push_back({ammo, value});
            }
            auto isAmmo = [](const TESForm* form) { return form && form->typeID == layout::kFormTypeAmmo; };
            for (const SupplyList& l : g_boxLists)
            {
                if (At<uint32_t>(l.list, layout::kLevListGlobal))
                    continue;
                forEachNode(reinterpret_cast<const uint8_t*>(l.list) + layout::kLevListEntries, [&](const uint8_t* e) {
                    if (isAmmo(*reinterpret_cast<const TESForm* const*>(e)))
                        g_ammoCounts.push_back({const_cast<uint8_t*>(e) + layout::kLevEntryCount,
                            *reinterpret_cast<const int16_t*>(e + layout::kLevEntryCount), false});
                });
            }
            size_t ammoInLists = g_ammoCounts.size();
            for (TESForm* box : LoadedOfType(layout::kFormTypeContainer))
                forEachNode(reinterpret_cast<const uint8_t*>(box) + layout::kContainerItemsOfBox, [&](const uint8_t* e) {
                    if (isAmmo(*reinterpret_cast<const TESForm* const*>(e + 4)))
                        g_ammoCounts.push_back({const_cast<uint8_t*>(e), *reinterpret_cast<const int32_t*>(e), true});
                });
            LOG_INFO("Balance: %zu kinds of ammo (value read as xNVSE does on %d of %d); %zu ammo entries in lists only "
                "boxes and vendors use, %zu in boxes' own items", g_ammoValues.size(), ammoChecked - ammoDiffer, ammoChecked,
                ammoInLists, g_ammoCounts.size() - ammoInLists);
            LOG_INFO("Balance: %zu medium and heavy armors (%d light; DR read as xNVSE does on %d of %d), %zu loot lists "
                "of only food, drink and medicine (%d food and %d medicine entries in loot lists), %zu only boxes and "
                "vendors use (of %zu they use; %zu kit out characters), %zu combat styles", g_armors.size(), light,
                checked - differ, checked, g_supplyLists.size(), food, medicine, g_boxLists.size(), boxLists.size(),
                kitLists.size(), g_styles.size());
        }

        int EffectTrait(uint32_t item, int trait, int value)
        {
            NVSEArrayVarInterface::Element result;
            TESForm* form = LookupForm(item);
            if (!g_effectTrait || !form || !Player() ||
                !g_scripts->CallFunction(g_effectTrait, Player(), nullptr, &result, 4, form, 0u,
                    static_cast<uint32_t>(trait), static_cast<uint32_t>(value)))
                return -1;
            return static_cast<int>(result.GetNumber());
        }
    }

    bool ApplyBalance(const coop::Balance* balance)
    {
        if (!Player())
            return false;
        for (Tuned& t : g_tuned)
            if (!t.read)
            {
                std::string value = Evaluate((std::string("GetNumericGameSetting ") + t.name).c_str());
                char* end = nullptr;
                t.original = std::strtof(value.c_str(), &end);
                t.read = end != value.c_str();
                if (!t.read)
                    LOG_WARN("Balance: couldn't read %s (%s)", t.name, value.c_str());
            }
        for (TunedEffect& e : g_tunedEffects)
            if (e.magnitude < 0)
            {
                e.magnitude = EffectTrait(e.item, 0, -1);
                e.duration = EffectTrait(e.item, 2, -1);
            }
        for (const Tuned& t : g_tuned)
        {
            if (!t.read)
                continue;
            float value = t.original;
            if (balance)
            {
                std::string name = t.name;
                if (name.compare(0, 15, "fDiffMultHPToPC") == 0)
                    value = t.original * balance->damageToPlayers;
                else if (name.compare(0, 15, "fDiffMultHPByPC") == 0)
                    value = t.original * balance->damageByPlayers;
                else if (name == "fAVDCarryWeightsBase")
                    value = balance->carryWeightBase;
                else if (name.compare(0, 13, "iXPRewardKill") == 0)
                    value = std::round(t.original * balance->killXpMult);
            }
            char line[128];
            if (t.name[0] == 'i')
                std::snprintf(line, sizeof(line), "SetNumericGameSetting %s %d", t.name, static_cast<int>(value));
            else
                std::snprintf(line, sizeof(line), "SetNumericGameSetting %s %.4f", t.name, value);
            RunConsoleLine(line);
        }
        if (!g_partsRead)
            ReadBodyParts();
        for (const PartMult& p : g_partMults)
        {
            bool head = p.part <= 2;
            float times = !balance ? 1.0f : head ? balance->headshotMult : balance->limbMult;
            BodyPartMult(p.list, p.part, p.original * times);
        }
        if (!g_armorAndLootRead)
            ReadArmorAndLoot();
        for (const ArmorDR& a : g_armors)
        {
            int extra = !balance ? 0 : a.heavy ? balance->heavyArmorDR : balance->mediumArmorDR;
            *reinterpret_cast<uint16_t*>(reinterpret_cast<uint8_t*>(a.armor) + layout::kArmorRating) =
                static_cast<uint16_t>(a.original + extra);
        }
        for (const StyleWas& s : g_styles)
        {
            auto* style = reinterpret_cast<uint8_t*>(s.style);
            bool usesCover = s.takeCover > 0;
            *reinterpret_cast<float*>(style + layout::kStyleTakeCover) = balance && usesCover ?
                (std::max)(s.takeCover, static_cast<float>(balance->takeCoverAtLeast)) : s.takeCover;
            *reinterpret_cast<float*>(style + layout::kStyleCoverRadius) = balance && usesCover ?
                s.coverRadius * balance->coverSearchMult : s.coverRadius;
            *(style + layout::kStyleSideStep) = balance && usesCover ?
                static_cast<uint8_t>((std::max)(static_cast<int>(s.sideStep), balance->sideStepChance)) : s.sideStep;
            *reinterpret_cast<uint16_t*>(style + layout::kStyleFlags) = balance ?
                static_cast<uint16_t>(s.flags | layout::kStyleFleeWhenHurt) : s.flags;
        }
        for (const SupplyList& l : g_supplyLists)
            *(reinterpret_cast<uint8_t*>(l.list) + layout::kLevListChanceNone) =
                balance ? coop::ScarceChanceNone(l.original, balance->suppliesKept) : l.original;
        for (const SupplyList& l : g_boxLists)
            *(reinterpret_cast<uint8_t*>(l.list) + layout::kLevListChanceNone) =
                balance ? coop::ScarceChanceNone(l.original, balance->boxLootKept) : l.original;
        for (const AmmoValue& a : g_ammoValues)
            *reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(a.ammo) + layout::kAmmoValue) =
                balance ? coop::AmmoValue(a.original, *balance) : a.original;
        for (const AmmoCount& c : g_ammoCounts)
        {
            int32_t count = balance ? coop::AmmoFound(c.original, *balance) : c.original;
            if (c.wide)
                *reinterpret_cast<int32_t*>(c.count) = count;
            else
                *reinterpret_cast<int16_t*>(c.count) = static_cast<int16_t>(count);
        }
        for (const TunedEffect& e : g_tunedEffects)
        {
            if (e.magnitude < 0 || e.duration < 0)
                continue;
            bool super = e.item == ids::kSuperStimpak;
            int magnitude = !balance ? e.magnitude : super ? balance->superStimpakPerSecond : balance->stimpakPerSecond;
            int duration = !balance ? e.duration : super ? balance->superStimpakSeconds : balance->stimpakSeconds;
            EffectTrait(e.item, 0, magnitude);
            EffectTrait(e.item, 2, duration);
        }
        SetLevelUpBalance(balance);
        LOG_INFO("Balance: %s (damage to players x%.2f, by players x%.2f, carry weight %.0f, Stimpak %d/s for %d s, "
            "skill points a level %d + half of Intelligence, kill XP x%.2f, ammo worth x%.1f and found x%.2f)",
            balance ? "co-op balanced" : "the game's own", balance ? balance->damageToPlayers : 1.0f,
            balance ? balance->damageByPlayers : 1.0f, balance ? balance->carryWeightBase : g_tuned[10].original,
            balance ? balance->stimpakPerSecond : g_tunedEffects[0].magnitude,
            balance ? balance->stimpakSeconds : g_tunedEffects[0].duration,
            balance ? balance->skillPointsBase : coop::kGameSkillPointsBase, balance ? balance->killXpMult : 1.0f,
            balance ? balance->ammoValueMult : 1.0f, balance ? balance->ammoFindKept : 1.0f);
        return true;
    }

    bool KeyDown(int key)
    {
        HWND front = GetForegroundWindow();
        DWORD process = 0;
        GetWindowThreadProcessId(front, &process);
        if (!front || process != GetCurrentProcessId() || key <= 0 || key > 255)
            return false;
        UINT vk = MapVirtualKeyA(static_cast<UINT>(key), MAPVK_VSC_TO_VK_EX);
        if (!vk)
            vk = MapVirtualKeyA(0xE000 | static_cast<UINT>(key), MAPVK_VSC_TO_VK_EX);
        return vk && (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0;
    }

    void ShowTalking(bool talking)
    {
        std::lock_guard<std::mutex> lock(g_chatMutex);
        if (g_chatTalking != talking)
        {
            g_chatTalking = talking;
            g_chatChanged = true;
        }
    }

    void CancelChat()
    {
        std::lock_guard<std::mutex> lock(g_chatMutex);
        if (!g_chatTyping)
            return;
        g_chatTyping = false;
        g_chatDraft.Type(0x1B);
        g_chatChanged = true;
    }

    bool ChatTyping()
    {
        std::lock_guard<std::mutex> lock(g_chatMutex);
        return g_chatTyping;
    }

    void TypeChat(unsigned char c)
    {
        if (g_gameWindow)
            PostMessageA(g_gameWindow, WM_CHAR, c, 0);
    }

    void ShowChatAbove(int slot, const TESObjectREFR* who, const std::string& text)
    {
        if (slot < 0 || slot >= kChatAboveSlots || !who)
            return;
        uint32_t ms = 4000 + 70 * static_cast<uint32_t>(text.size());
        g_above[slot] = ChatAbove{who->refID, text, GetTickCount() + (ms < 12000 ? ms : 12000), true, g_above[slot].shown};
    }

    namespace
    {
        struct Mark { uint32_t who = 0; std::string name; bool downed = false, shown = false; };
        Mark g_marks[kMarkSlots];
    }

    void ShowFriendMarkers(const std::vector<FriendMark>& friends)
    {
        for (int slot = 0; slot < kMarkSlots; ++slot)
        {
            Mark& m = g_marks[slot];
            TESObjectREFR* who = slot < static_cast<int>(friends.size()) ? friends[slot].who : nullptr;
            const std::string name = who ? friends[slot].text : std::string();
            bool downed = who && friends[slot].downed;
            float x = 0, y = 0;
            bool show = false;
            NVSEArrayVarInterface::Element result;
            if (who && g_onScreen && g_arrays && g_mark[slot] && Player())
            {
                MakeChatHud();
                if (g_scripts->CallFunction(g_onScreen, who, nullptr, &result, 1, who) && result.GetArray() &&
                    g_arrays->GetArraySize(result.GetArray()) == 3)
                {
                    NVSEArrayVarInterface::Element e[3];
                    if (g_arrays->GetElements(result.GetArray(), e, nullptr) && e[0].GetNumber() != 0)
                    {
                        x = static_cast<float>(e[1].GetNumber());
                        y = static_cast<float>(e[2].GetNumber());
                        show = x >= 0 && x <= 1 && y >= 0 && y <= 1;
                    }
                }
            }
            if (!show && !m.shown)
                continue;
            bool changed = !m.shown || m.who != (who ? who->refID : 0) || m.name != name || m.downed != downed;
            if (Player() && g_mark[slot])
                g_scripts->CallFunction(g_mark[slot], Player(), nullptr, nullptr, 5, name.empty() ? " " : name.c_str(),
                    *reinterpret_cast<uint32_t*>(&x), *reinterpret_cast<uint32_t*>(&y),
                    static_cast<uint32_t>(!show ? 0 : changed ? 2 : 1), static_cast<uint32_t>(downed ? 1 : 0));
            m.who = show ? who->refID : 0;
            m.name = show ? name : std::string();
            m.downed = show && downed;
            m.shown = show;
        }
    }

    void UpdateChatAbove()
    {
        uint32_t now = GetTickCount();
        for (int slot = 0; slot < kChatAboveSlots; ++slot)
        {
            ChatAbove& a = g_above[slot];
            if (!a.who && !a.shown)
                continue;
            NVSEArrayVarInterface::Element result;
            TESObjectREFR* who = a.who ? LookupRef(a.who) : nullptr;
            float x = 0, y = 0;
            bool show = who && static_cast<int32_t>(now - a.until) < 0 && DistanceToPlayer(who) < 3500 && g_onScreen &&
                g_arrays && g_chatAbove[slot];
            if (show)
            {
                MakeChatHud();
                show = false;
                if (g_scripts->CallFunction(g_onScreen, who, nullptr, &result, 1, who) && result.GetArray() &&
                    g_arrays->GetArraySize(result.GetArray()) == 3)
                {
                    NVSEArrayVarInterface::Element e[3];
                    if (g_arrays->GetElements(result.GetArray(), e, nullptr) && e[0].GetNumber() != 0)
                    {
                        x = static_cast<float>(e[1].GetNumber());
                        y = static_cast<float>(e[2].GetNumber());
                        show = x >= 0 && x <= 1 && y >= 0 && y <= 1;
                    }
                }
            }
            else if (static_cast<int32_t>(now - a.until) >= 0)
                a.who = 0;
            if (!show && !a.shown)
                continue;
            if (Player() && g_chatAbove[slot])
                g_scripts->CallFunction(g_chatAbove[slot], Player(), nullptr, nullptr, 4, a.text.c_str(),
                    *reinterpret_cast<uint32_t*>(&x), *reinterpret_cast<uint32_t*>(&y),
                    static_cast<uint32_t>(!show ? 0 : a.changed || !a.shown ? 2 : 1));
            a.changed = a.changed && !show;
            a.shown = show;
        }
    }

    std::vector<std::string> UpdateChat()
    {
        bool typing, changed, talking;
        std::string text;
        std::vector<std::string> sent;
        {
            std::lock_guard<std::mutex> lock(g_chatMutex);
            typing = g_chatTyping;
            changed = g_chatChanged;
            g_chatChanged = false;
            talking = g_chatTalking;
            text = g_chatDraft.Text();
            sent = std::move(g_chatSent);
            g_chatSent.clear();
        }
        bool entry;
        {
            std::lock_guard<std::mutex> lock(g_chatMutex);
            entry = g_entryState == EntryState::Typing;
        }
        bool keep = typing || entry;
        if (keep != !g_chatKeysOff.empty() && (keep || !g_chatKeysOff.empty()))
            KeepKeysFromGame(keep);
        bool show = typing || talking;
        if (changed || show != g_chatShown)
        {
            ShowChatLine(typing ? "Say: " + text + "_" : std::string("((( Talking )))"), show);
            g_chatShown = show;
        }
        return sent;
    }

    namespace
    {
        constexpr float kHavokUnitsPerGameUnit = 1.0f / 7.0f;
        constexpr float kPingRayLength = 50000.0f;
        constexpr int kPickSize = 0xB0;
        constexpr int kPickFrom = 0x00, kPickTo = 0x10, kPickFilter = 0x24, kPickFraction = 0x40, kPickExtra = 0x44,
            kPickShapeKey = 0x50;
        constexpr uint32_t kPickLayer = 6;

        uint32_t PlayerCollisionGroup()
        {
            __try
            {
                uintptr_t p = reinterpret_cast<uintptr_t>(Player());
                for (uint32_t offset : {layout::kActorProcess, 0x138u, 0x594u, 8u})
                {
                    if (!p)
                        return 0;
                    p = *reinterpret_cast<uintptr_t*>(p + offset);
                }
                return p ? *reinterpret_cast<uint32_t*>(p + 0x2C) & 0xFFFF0000u : 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return 0;
            }
        }

        bool RunPick(void* pick, void*& node)
        {
            __try
            {
                void* tes = *reinterpret_cast<void**>(layout::kTesSingleton);
                if (!tes)
                    return false;
                node = reinterpret_cast<void*(__thiscall*)(void*, void*, bool)>(addr::kTesPick)(tes, pick, true);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        TESObjectREFR* RefFromNode(void* node)
        {
            __try
            {
                return node ? reinterpret_cast<TESObjectREFR*(__cdecl*)(void*)>(addr::kRefFromNode)(node) : nullptr;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return nullptr;
            }
        }

        void RefName(TESObjectREFR* ref, char (&out)[64])
        {
            out[0] = 0;
            __try
            {
                const char* name = reinterpret_cast<const char*(__thiscall*)(TESObjectREFR*)>(addr::kRefFullName)(ref);
                if (name)
                    strncpy_s(out, name, _TRUNCATE);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                out[0] = 0;
            }
        }

        coop::PingThing ThingOf(TESObjectREFR* ref, std::string& name)
        {
            name.clear();
            if (!ref)
                return coop::PingThing::Scenery;
            if (IsActor(ref))
                return coop::PingThing::Actor;
            TESForm* base = ref->baseForm;
            if (!base)
                return coop::PingThing::Scenery;
            coop::PingThing thing = coop::PingThing::Scenery;
            switch (base->typeID)
            {
            case kFormType_TESObjectCONT:
            case kFormType_TESObjectARMO:
            case kFormType_TESObjectBOOK:
            case kFormType_TESObjectMISC:
            case kFormType_TESObjectWEAP:
            case kFormType_TESAmmo:
            case kFormType_TESKey:
            case kFormType_AlchemyItem:
            case kFormType_BGSNote:
            case kFormType_TESObjectIMOD:
            case kFormType_TESCaravanCard:
            case kFormType_TESCaravanMoney:
                thing = coop::PingThing::Loot;
                break;
            case kFormType_TESObjectACTI:
            case kFormType_BGSTerminal:
            case kFormType_TESFurniture:
                thing = coop::PingThing::Device;
                break;
            case kFormType_TESObjectDOOR:
                thing = coop::PingThing::Door;
                break;
            default:
                return thing;
            }
            char text[64];
            RefName(ref, text);
            name = text;
            return thing;
        }

        void NodeName(const void* node, char (&out)[64])
        {
            out[0] = 0;
            __try
            {
                const char* name = node ? *reinterpret_cast<const char* const*>(static_cast<const char*>(node) + 8) : nullptr;
                if (name)
                    strncpy_s(out, name, _TRUNCATE);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                out[0] = 0;
            }
        }

        bool CameraRay(float (&from)[3], float (&forward)[3])
        {
            __try
            {
                uintptr_t scene = *reinterpret_cast<uintptr_t*>(addr::kWorldSceneGraph);
                uintptr_t camera = scene ? *reinterpret_cast<uintptr_t*>(scene + addr::kSceneGraphCamera) : 0;
                if (!camera)
                    return false;
                const auto* place = reinterpret_cast<const float*>(camera + layout::kNodeWorldTranslate);
                const auto* turn = reinterpret_cast<const float*>(camera + layout::kNodeWorldRotate);
                for (int i = 0; i < 3; ++i)
                {
                    from[i] = place[i];
                    forward[i] = turn[i * 3];
                }
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }
    }

    bool CrosshairPoint(CrosshairPick& out)
    {
        float from[3], forward[3];
        if (!Player() || !CameraRay(from, forward))
            return false;
        alignas(16) unsigned char pick[kPickSize] = {};
        auto* start = reinterpret_cast<float*>(pick + kPickFrom);
        auto* end = reinterpret_cast<float*>(pick + kPickTo);
        for (int i = 0; i < 3; ++i)
        {
            start[i] = from[i] * kHavokUnitsPerGameUnit;
            end[i] = (from[i] + forward[i] * kPingRayLength) * kHavokUnitsPerGameUnit;
        }
        *reinterpret_cast<uint32_t*>(pick + kPickFilter) = PlayerCollisionGroup() | kPickLayer;
        *reinterpret_cast<float*>(pick + kPickFraction) = 1.0f;
        *reinterpret_cast<int32_t*>(pick + kPickExtra) = -1;
        *reinterpret_cast<int32_t*>(pick + kPickShapeKey) = -1;
        void* node = nullptr;
        if (!RunPick(pick, node))
            return false;
        float fraction = *reinterpret_cast<float*>(pick + kPickFraction);
        out.hit = fraction >= 0 && fraction < 1;
        out.distance = fraction * kPingRayLength;
        for (int i = 0; i < 3; ++i)
            out.at[i] = from[i] + forward[i] * out.distance;
        NodeName(node, out.what);
        TESObjectREFR* hitRef = out.hit ? RefFromNode(node) : nullptr;
        TESObjectREFR* aimed = CrosshairRef();
        if (aimed && !IsActor(aimed) && aimed != hitRef)
        {
            hitRef = aimed;
            out.hit = true;
            out.at[0] = aimed->posX;
            out.at[1] = aimed->posY;
            out.at[2] = aimed->posZ;
        }
        out.ref = RefId(hitRef);
        out.thing = out.hit ? ThingOf(hitRef, out.name) : coop::PingThing::Nothing;
        return true;
    }

    bool SpotOnScreen(const float (&at)[3], float& x, float& y, bool& inView)
    {
        NVSEArrayVarInterface::Element result;
        x = y = 0;
        inView = false;
        if (!g_spotOnScreen || !g_arrays || !Player())
            return false;
        if (!g_scripts->CallFunction(g_spotOnScreen, Player(), nullptr, &result, 3, *reinterpret_cast<const uint32_t*>(&at[0]),
                *reinterpret_cast<const uint32_t*>(&at[1]), *reinterpret_cast<const uint32_t*>(&at[2])) ||
            !result.GetArray() || g_arrays->GetArraySize(result.GetArray()) != 3)
            return false;
        NVSEArrayVarInterface::Element e[3];
        if (!g_arrays->GetElements(result.GetArray(), e, nullptr))
            return false;
        inView = e[0].GetNumber() != 0;
        x = static_cast<float>(e[1].GetNumber());
        y = static_cast<float>(e[2].GetNumber());
        return true;
    }

    namespace
    {
        bool BoundOf(TESObjectREFR* ref, float (&sphere)[4])
        {
            __try
            {
                const auto* node = ref ? reinterpret_cast<const uint8_t*>(ref->GetNiNode()) : nullptr;
                const float* bound = node ? *reinterpret_cast<const float* const*>(node + layout::kNodeWorldBound) : nullptr;
                if (!bound)
                    return false;
                std::copy_n(bound, 4, sphere);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }
    }

    bool OverHead(TESObjectREFR* ref, float (&at)[3], float fallbackHeight)
    {
        constexpr float kAbove = 12.0f;
        if (!ref || !ref->GetNiNode())
            return false;
        at[0] = ref->posX;
        at[1] = ref->posY;
        at[2] = ref->posZ + fallbackHeight;
        float sphere[4];
        if (BoundOf(ref, sphere) && std::isfinite(sphere[0] + sphere[1] + sphere[2] + sphere[3]) && sphere[3] > 4 &&
            sphere[3] < 1500 && std::fabs(sphere[0] - ref->posX) < 1500 && std::fabs(sphere[1] - ref->posY) < 1500 &&
            std::fabs(sphere[2] - ref->posZ) < 1500)
        {
            at[0] = sphere[0];
            at[1] = sphere[1];
            at[2] = (std::max)(sphere[2] + sphere[3] * 0.85f, ref->posZ) + kAbove;
        }
        return true;
    }

    bool WouldAttackPlayer(TESObjectREFR* actor)
    {
        if (!actor || !IsActor(actor) || IsTeammate(actor))
            return false;
        uint32_t target = CombatTarget(actor);
        if (target && Player() && target == Player()->refID)
            return true;
        return g_wouldAttack && Number(g_wouldAttack, actor) != 0;
    }

    void ShowPings(const std::array<PingMark, coop::kPingSlots>& marks, coop::PingIcons icons)
    {
        static coop::PingIcons s_icons = coop::PingIcons::HudColour;
        bool iconsChanged = icons != s_icons;
        s_icons = icons;
        static std::string s_text[coop::kPingSlots];
        static bool s_shown[coop::kPingSlots] = {};
        std::array<coop::PingLabelSpot, coop::kPingSlots> spots;
        std::array<bool, coop::kPingSlots> shown = {};
        for (int slot = 0; slot < coop::kPingSlots; ++slot)
        {
            float x = 0, y = 0;
            bool inView = false;
            shown[slot] = marks[slot].active && SpotOnScreen(marks[slot].at, x, y, inView);
            if (shown[slot])
                spots[slot] = coop::PlacePingLabel(x, y);
        }
        coop::SpreadPingLabels(spots, shown);
        for (int slot = 0; slot < coop::kPingSlots; ++slot)
        {
            const PingMark& m = marks[slot];
            bool show = shown[slot];
            if ((!show && !s_shown[slot]) || !g_pingLabel[slot] || !Player())
                continue;
            MakeChatHud();
            coop::PingLabelSpot spot = spots[slot];
            bool changed = show && (iconsChanged || !s_shown[slot] || s_text[slot] != m.text);
            g_scripts->CallFunction(g_pingLabel[slot], Player(), nullptr, nullptr, 6, m.text.empty() ? " " : m.text.c_str(),
                *reinterpret_cast<uint32_t*>(&spot.x), *reinterpret_cast<uint32_t*>(&spot.y),
                static_cast<uint32_t>(!show ? 0 : changed ? 2 : 1), static_cast<uint32_t>(m.kind), static_cast<uint32_t>(icons));
            s_text[slot] = show ? m.text : std::string();
            s_shown[slot] = show;
        }
    }

    void PlayPingSound(int choice)
    {
        struct SoundHandle { uint32_t id = 0xFFFFFFFF; uint8_t assumeSuccess = 0; uint32_t state = 0; };
        static const char* const kSounds[] = {"UIPopUpMapMarkerAdded", "UIPopUpMessageGeneral", "UIPopUpQuestNew",
            "UIRadioSignalFound", "UIMenuOK"};
        if (choice < 1 || choice > static_cast<int>(std::size(kSounds)))
            return;
        void* audio = reinterpret_cast<void*(__cdecl*)()>(addr::kAudioSingleton)();
        if (!audio)
            return;
        SoundHandle sound;
        reinterpret_cast<void*(__thiscall*)(void*, SoundHandle*, const char*, uint32_t)>(addr::kSoundHandleByEditorId)(audio,
            &sound, kSounds[choice - 1], 0x121);
        if (sound.id != 0xFFFFFFFF)
            reinterpret_cast<bool(__thiscall*)(SoundHandle*, bool)>(addr::kSoundHandlePlay)(&sound, false);
    }

    float DistanceToPlayer(const TESObjectREFR* ref)
    {
        TESObjectREFR* player = Player();
        if (!ref || !player)
            return 1e9f;
        float dx = ref->posX - player->posX, dy = ref->posY - player->posY, dz = ref->posZ - player->posZ;
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    }

    bool IsControlPressed(int control)
    {
        NVSEArrayVarInterface::Element result;
        if (!g_compiled || !Player() ||
            !g_scripts->CallFunction(g_controlPressed, Player(), nullptr, &result, 1, static_cast<uint32_t>(control)))
            return false;
        return result.GetNumber() != 0;
    }

    void MakeCompanion(TESObjectREFR* ref)
    {
        if (!g_compiled || !ref)
            return;
        TESForm* faction = LookupForm(ids::kPlayerFaction);
        if (!faction || faction->typeID != kFormType_TESFaction)
        {
            LOG_WARN("PlayerFaction not found; stand-ins are teammates only");
            faction = nullptr;
        }
        g_scripts->CallFunctionAlt(g_makeCompanion, ref, 1, faction);
    }

    std::vector<Hit> TakeHits()
    {
        std::vector<Hit> hits;
        for (const PendingHit& p : g_myHits)
        {
            TESObjectREFR* ref = LookupRef(p.refId);
            float lost = ref ? p.healthAtHit - Health(ref) : 0;
            LOG_DEBUG("%08X hit %08X for %.1f", p.attackerId, p.refId, lost);
            if (lost > 0)
                hits.push_back({p.refId, p.attackerId, lost, ref && IsDead(ref)});
        }
        g_myHits.clear();
        return hits;
    }

    float Aggression(TESObjectREFR* actor)
    {
        return g_getAggression && IsActor(actor) ? Number(g_getAggression, actor) : -1;
    }

    void SetAggression(TESObjectREFR* actor, float value)
    {
        if (g_compiled && g_setAggression && IsActor(actor))
            g_scripts->CallFunctionAlt(g_setAggression, actor, 1, FloatArg(value));
    }

    bool CanRaiseAlarm(TESObjectREFR* actor)
    {
        if (!IsActor(actor) || IsDead(actor) || !Is3DLoaded(actor) || LifeState(actor) != 0)
            return false;
        BaseProcess* process = static_cast<Actor*>(actor)->baseProcess;
        return process && process->processLevel == 0;
    }

    void AssaultAlarm(TESObjectREFR* victim)
    {
        if (g_compiled && g_assault && CanRaiseAlarm(victim))
            g_scripts->CallFunctionAlt(g_assault, victim, 0);
    }

    void StartCombatWith(TESObjectREFR* actor, TESObjectREFR* target)
    {
        if (g_compiled && g_sceneCombat && IsActor(actor) && IsActor(target) && !IsDead(actor))
            g_scripts->CallFunctionAlt(g_sceneCombat, actor, 1, target);
    }

    void ApplyHit(TESObjectREFR* target, TESObjectREFR* by, float damage)
    {
        if (!g_compiled || !target || !by)
            return;
        bool fighting = CombatTarget(target) != 0;
        TESObjectREFR* player = Player();
        coop::Pose me, at;
        constexpr float kNear = 6000;
        bool close = GetPose(player, me) && GetPose(target, at) && me.space == at.space &&
            std::hypot(me.x - at.x, me.y - at.y) < kNear;
        g_scripts->CallFunctionAlt(close || !g_hitFight ? g_hit : g_hitFight, player, 3, target, by, FloatArg(damage));
        if (close && !fighting && CanRaiseAlarm(target) && g_assault)
        {
            g_scripts->CallFunctionAlt(g_assault, target, 0);
            LOG_DEBUG("Combat: %08X raised an assault alarm: it fights the party (hit by %08X)", target->refID, by->refID);
        }
    }

    namespace
    {
        const void* MarkerData(const TESObjectREFR* marker);
    }

    std::vector<TESObjectREFR*> MapMarkers()
    {
        std::vector<TESObjectREFR*> out;
        const void* data = *reinterpret_cast<const void* const*>(addr::kDataHandler);
        if (!data)
            return out;
        ForEachIn(static_cast<const char*>(data) + layout::kDataHandlerWorldSpaces, [&](void* world)
        {
            const void* cell = At<const void*>(world, layout::kWorldSpaceCell);
            if (!cell)
                return;
            ForEachIn(static_cast<const char*>(cell) + layout::kCellObjects, [&](void* ref)
            {
                if (MarkerData(static_cast<TESObjectREFR*>(ref)))
                    out.push_back(static_cast<TESObjectREFR*>(ref));
            });
        });
        return out;
    }

    namespace
    {
        const void* MarkerData(const TESObjectREFR* marker)
        {
            const void* extra = marker ? ExtraOf(marker, layout::kExtraMapMarker) : nullptr;
            return extra ? At<const void*>(extra, layout::kMapMarkerData) : nullptr;
        }
    }

    bool CanTravelTo(const TESObjectREFR* marker)
    {
        const void* data = MarkerData(marker);
        return data && (At<uint8_t>(data, layout::kMarkerFlags) & layout::kMarkerCanTravel);
    }

    std::string MarkerName(const TESObjectREFR* marker)
    {
        const void* data = MarkerData(marker);
        const char* name = data ? At<const char*>(data, layout::kMarkerName) : nullptr;
        return name ? name : "";
    }

    void UnlockTravel(TESObjectREFR* marker)
    {
        if (g_compiled && g_showMap && marker)
            g_scripts->CallFunctionAlt(g_showMap, Player(), 1, marker);
    }

    bool MarkerShown(const TESObjectREFR* marker)
    {
        const void* data = MarkerData(marker);
        return data && (At<uint8_t>(data, layout::kMarkerFlags) & layout::kMarkerVisible);
    }

    void ShowMarker(TESObjectREFR* marker)
    {
        if (g_compiled && g_showMapOnly && marker)
            g_scripts->CallFunctionAlt(g_showMapOnly, Player(), 1, marker);
    }

    TESForm* TeleporterItem()
    {
        if (g_teleporter || !g_compiled || !Player())
            return g_teleporter;
        TESForm* original = LookupForm(ids::kStimpak);
        NVSEArrayVarInterface::Element result;
        if (!original || original->typeID != kFormType_AlchemyItem ||
            !g_scripts->CallFunction(g_clone, Player(), nullptr, &result, 1, original))
            return nullptr;
        TESForm* copy = result.GetTESForm();
        if (!copy || copy->typeID != kFormType_AlchemyItem)
            return nullptr;
        auto* item = static_cast<AlchemyItem*>(copy);
        SetName(item->fullName.name, "Co-op Teleporter");
        item->effects.list.m_listHead.data = nullptr;
        item->effects.list.m_listHead.next = nullptr;
        item->value = 0;
        if (g_questObject)
            g_scripts->CallFunctionAlt(g_questObject, Player(), 1, copy);
        g_teleporter = copy;
        LOG_INFO("Teleporter: item %08X made (a copy of %08X)", copy->refID, original->refID);
        return g_teleporter;
    }

    int ItemCount(TESObjectREFR* ref, TESForm* item)
    {
        NVSEArrayVarInterface::Element result;
        if (!g_itemCount || !ref || !item || !g_scripts->CallFunction(g_itemCount, ref, nullptr, &result, 1, item))
            return 0;
        return static_cast<int>(result.GetNumber());
    }

    void SetRefMapMarker(TESObjectREFR* ref, bool on)
    {
        static const CommandInfo* add = g_cmdTable ? g_cmdTable->GetByName("AddRefMapMarker") : nullptr;
        static const CommandInfo* remove = g_cmdTable ? g_cmdTable->GetByName("RemoveRefMapMarker") : nullptr;
        static bool warned = false;
        const CommandInfo* cmd = on ? add : remove;
        if (!cmd || !cmd->execute)
        {
            if (!warned)
                LOG_WARN("Map: no JIP AddRefMapMarker / RemoveRefMapMarker: friends aren't shown on the map");
            warned = true;
            return;
        }
        if (!ref)
            return;
        double result = 0;
        UInt32 offset = 0;
        cmd->execute(cmd->params, nullptr, ref, nullptr, nullptr, nullptr, &result, &offset);
    }

    void SetOnCompass(TESObjectREFR* actor, bool on)
    {
        void* player = Player();
        if (!player || !actor || actor == player)
            return;
        if (on)
        {
            using SetFn = void(__thiscall*)(void* pc, TESObjectREFR* target, uint8_t hostile, uint8_t hidden);
            reinterpret_cast<SetFn>(addr::kCompassTargetSet)(player, actor, 0, 0);
        }
        else
        {
            using RemoveFn = void(__thiscall*)(void* pc, TESObjectREFR* target);
            reinterpret_cast<RemoveFn>(addr::kCompassTargetRemove)(player, actor);
        }
    }

    TESObjectREFR* SitInNearestChair(TESObjectREFR* actor)
    {
        NVSEArrayVarInterface::Element result;
        if (!g_sitNearest || !actor || !g_scripts->CallFunction(g_sitNearest, Player(), nullptr, &result, 1, actor))
            return nullptr;
        TESForm* form = result.GetTESForm();
        return form && form->GetIsReference() ? static_cast<TESObjectREFR*>(form) : nullptr;
    }

    void PlayAnimFile(TESObjectREFR* actor, const std::string& path)
    {
        std::string file = _strnicmp(path.c_str(), "meshes\\", 7) == 0 ? path.substr(7) : path;
        if (!g_console || !actor || file.empty() || file.find('"') != std::string::npos)
            return;
        std::string line = "PlayAnimationPath \"" + file + "\" 0";
        if (g_console->version >= 3 && g_console->RunScriptLine2)
            g_console->RunScriptLine2(line.c_str(), actor, true);
    }

    namespace
    {
        // MiddleHighProcess +0x138: the actor's character controller; its collision object at +0x594 (a bhkWorldObject:
        // the havok object at +8, its collision filter info at +0x2C: layer in the low 7 bits, system group in the top
        // 16). bhkCharacterController SetCollisionFilter 0x00810FF0 sets it and updates the world's pairs
        uint32_t* ControllerFilter(TESObjectREFR* actor, void** controller)
        {
            BaseProcess* process = IsActor(actor) ? static_cast<Actor*>(actor)->baseProcess : nullptr;
            if (!process || process->processLevel > 1)
                return nullptr;
            void* ctrl = At<void*>(process, 0x138);
            void* object = ctrl ? At<void*>(ctrl, 0x594) : nullptr;
            void* havok = object ? At<void*>(object, 8) : nullptr;
            if (!havok || !Writable(static_cast<uint8_t*>(havok) + 0x2C, 4))
                return nullptr;
            *controller = ctrl;
            return reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(havok) + 0x2C);
        }
    }

    bool SetPassThrough(TESObjectREFR* actor, bool through)
    {
        void* ctrl = nullptr;
        void* ours = nullptr;
        uint32_t* filter = ControllerFilter(actor, &ctrl);
        uint32_t* mine = ControllerFilter(Player(), &ours);
        if (!filter || !mine)
            return false;
        uint32_t group = *mine & 0xFFFF0000u, now = *filter & 0xFFFF0000u;
        uint32_t to = now;
        if (through && group && now != group)
        {
            g_ownGroups[actor->refID] = now;
            to = group;
        }
        else if (!through && now == group)
        {
            auto own = g_ownGroups.find(actor->refID);
            if (own == g_ownGroups.end())
                return true;
            to = own->second;
            g_ownGroups.erase(own);
        }
        if (to == now)
            return true;
        reinterpret_cast<void(__thiscall*)(void*, uint32_t)>(0x00810FF0)(ctrl, (*filter & 0xFFFFu) | to);
        LOG_DEBUG("%08X %s our player (collision group %u, was %u)", actor->refID,
            through ? "passes through" : "collides with", to >> 16, now >> 16);
        return true;
    }

    void SetCollision(TESObjectREFR* actor, bool on)
    {
        if (g_compiled && g_collision && actor)
            g_scripts->CallFunctionAlt(g_collision, actor, 1, static_cast<uint32_t>(on ? 1 : 0));
        // SetCollisionFilter (0x810FF0) puts a controller back after ToggleObjectCollision
        void* ctrl = nullptr;
        if (uint32_t* filter = on ? ControllerFilter(actor, &ctrl) : nullptr)
            reinterpret_cast<void(__thiscall*)(void*, uint32_t)>(0x00810FF0)(ctrl, *filter);
    }

    void ShowReviveBar(const std::string& text)
    {
        static std::string s_shown;
        if (text == s_shown || !g_reviveBar || !Player())
            return;
        MakeChatHud();
        g_scripts->CallFunction(g_reviveBar, Player(), nullptr, nullptr, 2, text.empty() ? " " : text.c_str(),
            static_cast<uint32_t>(text.empty() ? 0 : 1));
        s_shown = text;
    }

    bool IsStandIn(const TESObjectREFR* ref)
    {
        const TESForm* base = ref ? ref->baseForm : nullptr;
        return g_noTalk && base && base->typeID == kFormType_TESNPC &&
            static_cast<const TESActorBase*>(base)->scriptable.script == g_noTalk;
    }

    namespace
    {
        uintptr_t g_teammateCall = 0;

        bool __fastcall SkipWatcherHook(TESObjectREFR* actor)
        {
            using Fn = bool(__thiscall*)(TESObjectREFR*);
            if (reinterpret_cast<Fn>(g_teammateCall)(actor))
                return true;
            if (!IsStandIn(actor))
                return false;
            static std::atomic<uint32_t> s_skipped{0};
            uint32_t n = ++s_skipped;
            if (n == 1 || n % 3600 == 0)
                LOG_INFO("Sneak: another player's character %08X doesn't count as seeing us (%u so far)",
                    actor->refID, n);
            return true;
        }
    }

    bool InstallAllyDetectionSkip()
    {
        if (g_teammateCall)
            return true;
        uintptr_t was = HookCall(addr::kDetectionTeammateCall, reinterpret_cast<const void*>(&SkipWatcherHook));
        if (!was)
            return false;
        g_teammateCall = was;
        if (was != addr::kActorIsTeammate)
            LOG_INFO("Sneak: another plugin hooks the sneak meter's teammate check too (%08X); ours passes on to it",
                static_cast<unsigned>(was));
        return true;
    }

    namespace
    {
        constexpr size_t kMaxAnchors = 8;
        std::atomic<uint32_t> g_anchors[kMaxAnchors] = {};
        constexpr int kGates = 4;
        uintptr_t g_nearPlayerCall[kGates] = {};
        std::atomic<uint32_t> g_gateCalls[kGates] = {}, g_gateHelped[kGates] = {};
        std::atomic<uint32_t> g_ownCellPicks{0};

        template <int I>
        float __fastcall NearPlayerDistance(TESObjectREFR* from, void*, TESObjectREFR* player, char a, char b)
        {
            using Fn = float(__thiscall*)(TESObjectREFR*, TESObjectREFR*, char, char);
            float d = reinterpret_cast<Fn>(g_nearPlayerCall[I])(from, player, a, b);
            float before = d;
            ++g_gateCalls[I];
            for (const std::atomic<uint32_t>& id : g_anchors)
                if (uint32_t ref = id.load(std::memory_order_relaxed))
                    if (TESObjectREFR* other = LookupRef(ref))
                    {
                        if (other == from)
                        {
                            d = 0;
                            break;
                        }
                        float e = reinterpret_cast<Fn>(addr::kRefGetDistance)(from, other, a, b);
                        if (e < d)
                            d = e;
                    }
            if (before >= 8192 && d < 8192)
                ++g_gateHelped[I];
            return d;
        }
    }

    bool Sees(TESObjectREFR* watcher, TESObjectREFR* target)
    {
        if (!IsActor(watcher) || !IsActor(target) || !Is3DLoaded(watcher) || !Is3DLoaded(target))
            return false;
        BaseProcess* process = static_cast<Actor*>(watcher)->baseProcess;
        if (!process || process->processLevel != 0)
            return false;
        int how = 3;
        using SightFn = bool(__thiscall*)(TESObjectREFR*, bool, TESObjectREFR*, bool, int*, bool);
        return reinterpret_cast<SightFn>(addr::kActorSightTest)(watcher, true, target, true, &how, true);
    }

    std::string SightTest(uint32_t watcherId, uint32_t targetId)
    {
        TESObjectREFR* watcher = LookupRef(watcherId);
        TESObjectREFR* target = LookupRef(targetId);
        if (!IsActor(watcher) || !IsActor(target))
            return "both must be actors here";
        for (TESObjectREFR* who : {watcher, target})
        {
            BaseProcess* process = static_cast<Actor*>(who)->baseProcess;
            if (!process || process->processLevel != 0 || !Is3DLoaded(who))
                return "both must be loaded, high-process actors";
        }
        int how = 3;
        using SightFn = bool(__thiscall*)(TESObjectREFR*, bool, TESObjectREFR*, bool, int*, bool);
        bool ray = reinterpret_cast<SightFn>(addr::kActorSightTest)(watcher, true, target, true, &how, true);
        bool cached = reinterpret_cast<SightFn>(addr::kActorSightTest)(watcher, false, target, true, nullptr, false);
        bool detected = false, visible = false;
        using ScoreFn = int(__thiscall*)(TESObjectREFR*, bool, TESObjectREFR*, bool*, bool, bool, int, bool*);
        int score = reinterpret_cast<ScoreFn>(addr::kActorDetectionScore)(watcher, true, target, &detected, false,
            false, 0, &visible);
        bool inFight = false, seenInFight = false;
        int fightScore = reinterpret_cast<ScoreFn>(addr::kActorDetectionScore)(watcher, true, target, &inFight, false,
            true, 0, &seenInFight);
        char text[260];
        snprintf(text, sizeof(text), "%08X -> %08X: ray %d (how %d), cached %d; score %d, detected %d, visible %d; as in "
            "a fight: score %d, detected %d", watcherId, targetId, ray, how, cached, score, detected, visible, fightScore,
            inFight);
        return text;
    }

    std::string DetectionStats()
    {
        char text[320];
        snprintf(text, sizeof(text), "detection passes %u (near a friend only: %u); candidates %u (%u); scores: "
            "watchers %u (%u), targets %u (%u); sight rays in the NPC's own cell %u", g_gateCalls[0].load(),
            g_gateHelped[0].load(), g_gateCalls[1].load(), g_gateHelped[1].load(), g_gateCalls[2].load(),
            g_gateHelped[2].load(), g_gateCalls[3].load(), g_gateHelped[3].load(), g_ownCellPicks.load());
        return text;
    }

    namespace
    {
        uintptr_t g_pickNext[2] = {};

        void* __cdecl PickInCell(void* tes, void* pick, const TESObjectCELL* cell, int which)
        {
            using PickFn = void*(__thiscall*)(void*, void*);
            TESObjectREFR* player = Player();
            const TESObjectCELL* here = player ? player->parentCell : nullptr;
            if (cell && here && cell != here)
            {
                uint8_t state = At<uint8_t>(cell, layout::kCellStateByte);
                bool cellInside = (At<uint8_t>(cell, layout::kCellFlags) & 1) != 0;
                bool weInside = (At<uint8_t>(here, layout::kCellFlags) & 1) != 0;
                if ((state == 5 || state == 6) && (cellInside || weInside))
                {
                    ++g_ownCellPicks;
                    return reinterpret_cast<PickFn>(addr::kCellPick)(const_cast<TESObjectCELL*>(cell), pick);
                }
            }
            return reinterpret_cast<PickFn>(g_pickNext[which])(tes, pick);
        }

        __declspec(naked) void PickStubSight()
        {
            __asm {
                push 0
                push dword ptr [ebp - 0x2C]
                push dword ptr [esp + 12]
                push ecx
                call PickInCell
                add esp, 16
                ret 4
            }
        }
        __declspec(naked) void PickStubVisible()
        {
            __asm {
                push 1
                push dword ptr [ebp - 0x20]
                push dword ptr [esp + 12]
                push ecx
                call PickInCell
                add esp, 16
                ret 4
            }
        }
    }

    void SetDetectionAnchors(const std::vector<uint32_t>& refs)
    {
        for (size_t i = 0; i < kMaxAnchors; ++i)
            g_anchors[i].store(i < refs.size() ? refs[i] : 0, std::memory_order_relaxed);
    }

    bool InstallDetectionNearFriends()
    {
        if (g_nearPlayerCall[0])
            return true;
        const uintptr_t sites[kGates] = {addr::kDetectionNearPlayerCall, addr::kDetectionTargetNearPlayerCall,
            addr::kScoreWatcherNearPlayerCall, addr::kScoreTargetNearPlayerCall};
        const void* hooks[kGates] = {reinterpret_cast<const void*>(&NearPlayerDistance<0>),
            reinterpret_cast<const void*>(&NearPlayerDistance<1>), reinterpret_cast<const void*>(&NearPlayerDistance<2>),
            reinterpret_cast<const void*>(&NearPlayerDistance<3>)};
        for (uintptr_t site : sites)
            if (*reinterpret_cast<const uint8_t*>(site) != 0xE8)
                return false;
        const uintptr_t pickSites[2] = {addr::kTesPickCallSight, addr::kTesPickCallVisible};
        const void* pickStubs[2] = {reinterpret_cast<const void*>(&PickStubSight),
            reinterpret_cast<const void*>(&PickStubVisible)};
        for (uintptr_t site : pickSites)
            if (*reinterpret_cast<const uint8_t*>(site) != 0xE8)
                return false;
        for (int i = 0; i < 2; ++i)
        {
            g_pickNext[i] = HookCall(pickSites[i], pickStubs[i]);
            if (g_pickNext[i] != addr::kTesPickPlain)
                LOG_INFO("Detection: another plugin hooks the game's pick call at %08X too (%08X); ours passes on to it",
                    static_cast<unsigned>(pickSites[i]), static_cast<unsigned>(g_pickNext[i]));
        }
        for (int i = 0; i < kGates; ++i)
        {
            g_nearPlayerCall[i] = HookCall(sites[i], hooks[i]);
            if (g_nearPlayerCall[i] != addr::kRefGetDistance)
                LOG_INFO("Detection: another plugin hooks the game's call at %08X too (%08X); ours passes on to it",
                    static_cast<unsigned>(sites[i]), static_cast<unsigned>(g_nearPlayerCall[i]));
        }
        return true;
    }

    void HideTalkPromptOnFriends()
    {
        static const TESObjectREFR* s_logged = nullptr;
        void* hud = *reinterpret_cast<void**>(addr::kHudMainMenu);
        TESObjectREFR* ref = hud ? At<TESObjectREFR*>(hud, layout::kHudPromptRef) : nullptr;
        if (!IsStandIn(ref))
        {
            s_logged = nullptr;
            return;
        }
        using GetFloat = float(__thiscall*)(const void*, uint32_t);
        using SetFloat = void(__thiscall*)(void*, uint32_t, float, bool);
        int hidden = 0;
        for (uint32_t offset : layout::kHudPromptTiles)
        {
            void* tile = At<void*>(hud, offset);
            if (tile && reinterpret_cast<GetFloat>(addr::kTileGetValueFloat)(tile, layout::kTileVisible) != 0)
            {
                reinterpret_cast<SetFloat>(addr::kTileSetValueFloat)(tile, layout::kTileVisible, 0, true);
                ++hidden;
            }
        }
        if (hidden && s_logged != ref)
        {
            s_logged = ref;
            LOG_INFO("Talk prompt hidden on another player's character %08X (%d tiles)", ref->refID, hidden);
        }
    }

    namespace
    {
        const void* ChildTile(const void* parent, const char* name)
        {
            int guard = 0;
            for (const void* node = parent ? At<const void*>(parent, layout::kTileFirstChild) : nullptr;
                 node && guard < 1024; node = At<const void*>(node, layout::kChildNodeNext), ++guard)
            {
                const void* child = At<const void*>(node, layout::kChildNodeTile);
                const char* childName = child ? At<const char*>(child, layout::kTileName) : nullptr;
                if (childName && _stricmp(childName, name) == 0)
                    return child;
            }
            return nullptr;
        }

        float TileValue(const void* tile, uint32_t trait)
        {
            using GetFloat = float(__thiscall*)(const void*, uint32_t);
            return tile ? reinterpret_cast<GetFloat>(addr::kTileGetValueFloat)(tile, trait) : 0;
        }

        void ScaleTile(const void* tile, float scale)
        {
            char* node = tile ? At<char*>(tile, layout::kTileNode) : nullptr;
            if (!node)
                return;
            *reinterpret_cast<float*>(node + layout::kNiLocalScale) = scale;
            char* const* children = At<char* const*>(node, layout::kNiNodeChildren);
            uint16_t slots = At<uint16_t>(node, layout::kNiNodeChildSlots);
            for (uint16_t i = 0; children && i < slots && i < 64; ++i)
                if (children[i])
                    std::fill_n(reinterpret_cast<float*>(children[i] + layout::kNiLocalTranslate), 3, 0.0f);
            struct { float time = 0; uint8_t flags[12] = {}; } update;
            using Fn = void(__thiscall*)(void*, void*);
            reinterpret_cast<Fn>(addr::kNiAVObjectUpdate)(node, &update);
        }

        struct TalkSlot
        {
            const void* tile = nullptr;
            uint32_t id = 0;
            uint32_t look = 0xFFFFFFFF;
            float place[7] = {-1, -1, -1, -1, -1, -1, -1};
            float back[7] = {-1, -1, -1, -1, -1, -1, -1};
            float side[2] = {-1, -1};
        };
        TalkSlot g_talkSlots[kTalkSlots];

        template <size_t N> bool Changed(float (&cached)[N], const float (&now)[N])
        {
            bool same = true;
            for (size_t i = 0; i < N; ++i)
                same = same && std::fabs(now[i] - cached[i]) < 0.5f;
            if (!same)
                std::copy(std::begin(now), std::end(now), cached);
            return !same;
        }

        void PlaceTalkSlot(int slot, const float (&place)[7], const float (&back)[7], const float (&side)[2])
        {
            TalkSlot& s = g_talkSlots[slot];
            if (g_talkSide[slot] && Changed(s.side, side))
                g_scripts->CallFunction(g_talkSide[slot], Player(), nullptr, nullptr, 2, FloatArg(side[0]),
                    FloatArg(side[1]));
            if (g_talkPlace[slot] && Changed(s.place, place))
                g_scripts->CallFunction(g_talkPlace[slot], Player(), nullptr, nullptr, 7, FloatArg(place[0]),
                    FloatArg(place[1]), FloatArg(place[2]), FloatArg(place[3]), FloatArg(place[4]),
                    static_cast<uint32_t>(place[5]), FloatArg(place[6]));
            if (g_talkBack[slot] && Changed(s.back, back))
                g_scripts->CallFunction(g_talkBack[slot], Player(), nullptr, nullptr, 7, FloatArg(back[0]),
                    FloatArg(back[1]), FloatArg(back[2]), FloatArg(back[3]), FloatArg(back[4]), FloatArg(back[5]),
                    FloatArg(back[6]));
        }
    }

    void ShowTalkLog(const std::vector<coop::TalkLog::Shown>& lines, const TalkLogLook& look)
    {
        constexpr float kTop = 24, kAlpha = 235, kLineAlpha = 150;
        constexpr float kBarAlpha = 120, kBarPad = 6, kBarSide = 8;
        constexpr float kDividerPerWidth = 740.0f / 600, kDividerHeight = 8, kTextLine = 32, kUnderLetters = 0.2f;
        static const char kLeftLine[] = "interface\\shared\\line\\glow_tip_line_horizontal.dds";
        static const char kRightLine[] = "interface\\nvcoop\\talk_divider_right.dds";
        constexpr uint32_t kXTrait = 0xFA1, kYTrait = 0xFA2, kHeight = 0xFB0, kWidthTrait = 0xFB1;
        constexpr float kJustifyLeft = 1, kJustifyRight = 4;
        constexpr float kHpFallbackX = 40, kHpFallbackFromBottom = 960 - 803;
        static bool s_showing = true;
        if (!Player() || !g_talkText[0] || !g_talkPlace[0] || !g_talkBack[0] || !g_chatHud ||
            (lines.empty() && !s_showing))
            return;
        MakeChatHud();
        auto* manager = *reinterpret_cast<const uint8_t* const*>(addr::kInterfaceManager);
        const void* root = manager ? At<const void*>(manager, layout::kInterfaceMenuRoot) : nullptr;
        const void* hud = ChildTile(root, "HUDMainMenu");
        if (!hud)
            return;
        const void* text[kTalkSlots] = {};
        const void* edges[kTalkSlots][kTalkEdges] = {};
        const void* hitPoints = nullptr;
        int guard = 0;
        for (const void* node = At<const void*>(hud, layout::kTileFirstChild); node && guard < 4096;
             node = At<const void*>(node, layout::kChildNodeNext), ++guard)
        {
            const void* child = At<const void*>(node, layout::kChildNodeTile);
            const char* name = child ? At<const char*>(child, layout::kTileName) : nullptr;
            if (name && !hitPoints && _stricmp(name, "HitPoints") == 0)
                hitPoints = child;
            if (!name || std::strncmp(name, "NVCoopTalk", 10) != 0)
                continue;
            bool isEdge = std::strncmp(name + 10, "Edge", 4) == 0;
            char* end = nullptr;
            const char* digits = name + (isEdge ? 14 : 10);
            if (*digits < '0' || *digits > '9')
                continue;
            long slot = std::strtol(digits, &end, 10);
            if (slot < 0 || slot >= kTalkSlots)
                continue;
            if (!isEdge)
                text[slot] = child;
            else if (*end == 'x' && end[1] >= '0' && end[1] < '0' + kTalkEdges)
                edges[slot][end[1] - '0'] = child;
        }

        float scale = std::clamp(look.scale, 0.2f, 3.0f);
        const float width = std::clamp(look.width, 200.0f, 1200.0f);
        uint32_t lookKey = (look.alignRight ? 1u << 25 : 0) | (look.hudColor ? 1u << 24 : 0) | look.red << 16 |
            look.green << 8 | look.blue;
        auto rightOf = [&](const coop::TalkLog::Shown& l) { return l.mine || look.alignRight; };
        int style = std::clamp(look.style, 0, 3);
        bool used[kTalkSlots] = {};
        const float units = *reinterpret_cast<const float*>(addr::kMenuUnitsPerPixel);
        const float settingHeight = static_cast<float>(*reinterpret_cast<const int32_t*>(addr::kDisplayHeightSetting + 4))
            * units;
        const float settingWidth = static_cast<float>(*reinterpret_cast<const int32_t*>(addr::kDisplayWidthSetting + 4))
            * units;
        float screenHeight = TileValue(root, kHeight), screenWidth = TileValue(root, kWidthTrait);
        if (screenHeight < 200 || screenWidth < 200)
            screenHeight = settingHeight, screenWidth = settingWidth;
        float hpX = TileValue(hitPoints, kXTrait), hpTop = TileValue(hitPoints, kYTrait);
        bool hpRead = hitPoints && hpTop > 0;
        if (!hpRead)
            hpX = kHpFallbackX, hpTop = screenHeight - kHpFallbackFromBottom;
        static bool s_sizeLogged = false, s_hpWasRead = false;
        if (!s_sizeLogged || hpRead != s_hpWasRead)
        {
            s_sizeLogged = true;
            s_hpWasRead = hpRead;
            LOG_INFO("Talk log: the screen is %.0f by %.0f in menu units (display settings: %.0f by %.0f); the HP bar "
                "at x %.0f, top %.0f, %.0f high (%s)", screenWidth, screenHeight, settingWidth, settingHeight, hpX,
                hpTop, TileValue(hitPoints, kHeight), hpRead ? "its HUD tile" : "not found: the vanilla HUD's place");
        }
        float heights[kTalkSlots] = {};
        float total = 0;
        size_t count = 0;
        for (const coop::TalkLog::Shown& l : lines)
        {
            int slot = static_cast<int>(l.id % kTalkSlots);
            TalkSlot& s = g_talkSlots[slot];
            if (s.tile != text[slot])
                s = TalkSlot{text[slot]};
            size_t at = count++;
            if (!text[slot] || at >= static_cast<size_t>(kTalkSlots))
                continue;
            used[slot] = true;
            uint32_t lineKey = lookKey | (rightOf(l) ? 1u << 26 : 0);
            if (s.id != l.id || s.look != lineKey)
            {
                g_scripts->CallFunction(g_talkText[slot], Player(), nullptr, nullptr, 7,
                    l.text.empty() ? " " : l.text.c_str(), FloatArg(look.hudColor ? 255.0f : -1.0f),
                    FloatArg(look.red), FloatArg(look.green), FloatArg(look.blue),
                    FloatArg(rightOf(l) ? kJustifyRight : kJustifyLeft), rightOf(l) ? kRightLine : kLeftLine);
                s.id = l.id;
                s.look = lineKey;
            }
            ScaleTile(text[slot], scale);
            for (const void* edge : edges[slot])
                ScaleTile(edge, scale);
            float measured = TileValue(text[slot], kHeight);
            heights[at] = (measured > 0 ? measured : kTextLine) * scale;
            total += heights[at] + look.gap;
        }
        coop::TalkLogCorner corner = look.place == 1 ?
            coop::PlaceTalkLog(look.xPercent, look.yPercent, screenWidth, screenHeight, width, total) :
            coop::PlaceTalkLogAboveHp(hpX, hpTop, screenWidth, screenHeight, width, total);
        const float lineWidth = width * kDividerPerWidth;
        const float baseX = look.alignRight ? corner.x + width : corner.x;
        const float baseSide[2] = {look.alignRight ? corner.x + width - lineWidth : corner.x, corner.x - kBarSide};
        float y = corner.y;
        count = 0;
        for (const coop::TalkLog::Shown& l : lines)
        {
            int slot = static_cast<int>(l.id % kTalkSlots);
            size_t at = count++;
            if (!text[slot] || at >= static_cast<size_t>(kTalkSlots))
                continue;
            float height = heights[at];
            float alpha = kAlpha * l.alpha;
            const float textX = rightOf(l) ? corner.x + width : corner.x;
            const float side[2] = {rightOf(l) ? corner.x + width - lineWidth : corner.x, corner.x - kBarSide};
            const float place[7] = {y, width / scale, alpha, style == 1 || style == 2 ? alpha : 0,
                style == 2 ? 2.0f : 1.0f, style == 1 ? 1.0f : style == 2 ? 2.0f : 0.0f, textX};
            float divider = y + height + look.gap / 2 - kTextLine * kUnderLetters * scale;
            const float back[7] = {divider - kDividerHeight / 2, lineWidth, look.dividers ? kLineAlpha * l.alpha : 0,
                y - kBarPad / 2, height + kBarPad, width + 2 * kBarSide, style == 3 ? kBarAlpha * l.alpha : 0};
            PlaceTalkSlot(slot, place, back, side);
            y += height + look.gap;
        }
        for (int slot = 0; slot < kTalkSlots; ++slot)
            if (!used[slot])
            {
                g_talkSlots[slot].id = 0;
                float x = g_talkSlots[slot].place[6];
                const float hidden[7] = {kTop, width, 0, 0, 1, 0, x < 0 ? baseX : x};
                const float hiddenBack[7] = {kTop, width, 0, kTop, 1, width, 0};
                PlaceTalkSlot(slot, hidden, hiddenBack, baseSide);
            }
        s_showing = !lines.empty();
    }

    namespace
    {
        struct FeedSlot
        {
            const void* tile = nullptr;
            bool filled = false;
            std::string text;
            bool alignRight = false;
            float place[7] = {-1, -1, -1, -1, -1, -1, -1};
            float back[7] = {-1, -1, -1, -1, -1, -1, -1};
            float side[2] = {-1, -1};
        };
        FeedSlot g_feedSlots[kFeedSlots];

        void PlaceFeedSlot(int slot, const float (&place)[7], const float (&back)[7], const float (&side)[2])
        {
            FeedSlot& s = g_feedSlots[slot];
            if (g_feedSide[slot] && Changed(s.side, side))
                g_scripts->CallFunction(g_feedSide[slot], Player(), nullptr, nullptr, 2, FloatArg(side[0]), FloatArg(side[1]));
            if (g_feedPlace[slot] && Changed(s.place, place))
                g_scripts->CallFunction(g_feedPlace[slot], Player(), nullptr, nullptr, 7, FloatArg(place[0]),
                    FloatArg(place[1]), FloatArg(place[2]), FloatArg(place[3]), FloatArg(place[4]),
                    static_cast<uint32_t>(place[5]), FloatArg(place[6]));
            if (g_feedBack[slot] && Changed(s.back, back))
                g_scripts->CallFunction(g_feedBack[slot], Player(), nullptr, nullptr, 7, FloatArg(back[0]),
                    FloatArg(back[1]), FloatArg(back[2]), FloatArg(back[3]), FloatArg(back[4]), FloatArg(back[5]),
                    FloatArg(back[6]));
        }
    }

    void ShowChatPanel(const std::vector<coop::ChatPanelRow>& rows, const ChatPanelLook& look)
    {
        constexpr float kAlpha = 235, kLineAlpha = 150, kBarAlpha = 120, kBarPad = 6, kBarSide = 8;
        constexpr float kDividerPerWidth = 740.0f / 600, kDividerHeight = 8, kTextLine = 32, kUnderLetters = 0.2f;
        constexpr uint32_t kHeight = 0xFB0, kWidthTrait = 0xFB1;
        constexpr float kJustifyLeft = 1, kJustifyRight = 4;
        static const char kLeftLine[] = "interface\\shared\\line\\glow_tip_line_horizontal.dds";
        static const char kRightLine[] = "interface\\nvcoop\\talk_divider_right.dds";
        static bool s_showing = false;
        const int count = (std::min)(static_cast<int>(rows.size()), kFeedSlots);
        if (!Player() || !g_feedText[0] || !g_feedPlace[0] || !g_feedBack[0] || !g_feedSide[0] || !g_chatHud ||
            (count == 0 && !s_showing))
            return;
        MakeChatHud();
        auto* manager = *reinterpret_cast<const uint8_t* const*>(addr::kInterfaceManager);
        const void* root = manager ? At<const void*>(manager, layout::kInterfaceMenuRoot) : nullptr;
        const void* hud = ChildTile(root, "HUDMainMenu");
        if (!hud)
            return;
        const void* text[kFeedSlots] = {};
        const void* edges[kFeedSlots][kFeedEdges] = {};
        int guard = 0;
        for (const void* node = At<const void*>(hud, layout::kTileFirstChild); node && guard < 4096;
             node = At<const void*>(node, layout::kChildNodeNext), ++guard)
        {
            const void* child = At<const void*>(node, layout::kChildNodeTile);
            const char* name = child ? At<const char*>(child, layout::kTileName) : nullptr;
            if (!name || std::strncmp(name, "NVCoopFeed", 10) != 0)
                continue;
            bool isEdge = std::strncmp(name + 10, "Edge", 4) == 0;
            char* end = nullptr;
            const char* digits = name + (isEdge ? 14 : 10);
            if (*digits < '0' || *digits > '9')
                continue;
            long slot = std::strtol(digits, &end, 10);
            if (slot < 0 || slot >= kFeedSlots)
                continue;
            if (!isEdge)
                text[slot] = child;
            else if (*end == 'x' && end[1] >= '0' && end[1] < '0' + kFeedEdges)
                edges[slot][end[1] - '0'] = child;
        }

        const float scale = std::clamp(look.scale, 0.2f, 3.0f);
        const float width = std::clamp(look.width, 200.0f, 1200.0f);
        const int style = std::clamp(look.style, 0, 3);
        float heights[kFeedSlots] = {};
        float total = 0;
        for (int slot = 0; slot < count; ++slot)
        {
            FeedSlot& s = g_feedSlots[slot];
            if (s.tile != text[slot])
                s = FeedSlot{text[slot]};
            if (!text[slot])
                continue;
            const std::string& line = rows[slot].text;
            if (!s.filled || s.text != line || s.alignRight != look.alignRight)
            {
                g_scripts->CallFunction(g_feedText[slot], Player(), nullptr, nullptr, 3, line.empty() ? " " : line.c_str(),
                    FloatArg(look.alignRight ? kJustifyRight : kJustifyLeft), look.alignRight ? kRightLine : kLeftLine);
                s.filled = true;
                s.text = line;
                s.alignRight = look.alignRight;
            }
            ScaleTile(text[slot], scale);
            for (const void* edge : edges[slot])
                ScaleTile(edge, scale);
            float measured = TileValue(text[slot], kHeight);
            heights[slot] = (measured > 0 ? measured : kTextLine) * scale;
            total += heights[slot] + look.gap;
        }
        float screenHeight = TileValue(root, kHeight), screenWidth = TileValue(root, kWidthTrait);
        if (screenHeight < 200)
            screenHeight = static_cast<float>(*reinterpret_cast<const int32_t*>(addr::kDisplayHeightSetting + 4)) *
                *reinterpret_cast<const float*>(addr::kMenuUnitsPerPixel);
        if (screenWidth < 200)
            screenWidth = screenHeight * 16 / 9;
        coop::FeedCorner corner = coop::PlaceFeed(look.xPercent, look.yPercent, screenWidth, screenHeight, width, total,
            look.alignRight);
        const float textX = look.alignRight ? corner.left + width : corner.left;
        const float lineWidth = width * kDividerPerWidth;
        const float side[2] = {look.alignRight ? corner.left + width - lineWidth : corner.left, corner.left - kBarSide};
        float y = corner.top;
        for (int slot = 0; slot < kFeedSlots; ++slot)
        {
            if (slot >= count || !text[slot])
            {
                g_feedSlots[slot].filled = false;
                const float hidden[7] = {corner.top, width / scale, 0, 0, 1, 0, textX};
                const float hiddenBack[7] = {corner.top, lineWidth, 0, corner.top, 1, width + 2 * kBarSide, 0};
                PlaceFeedSlot(slot, hidden, hiddenBack, side);
                continue;
            }
            const float fade = std::clamp(rows[slot].alpha, 0.0f, 1.0f);
            const float alpha = kAlpha * fade;
            const float height = heights[slot];
            const float place[7] = {y, width / scale, alpha, style == 1 || style == 2 ? alpha : 0, style == 2 ? 2.0f : 1.0f,
                style == 1 ? 1.0f : style == 2 ? 2.0f : 0.0f, textX};
            const float divider = y + height + look.gap / 2 - kTextLine * kUnderLetters * scale;
            const float back[7] = {divider - kDividerHeight / 2, lineWidth, look.dividers ? kLineAlpha * fade : 0,
                y - kBarPad / 2, height + kBarPad, width + 2 * kBarSide, style == 3 ? kBarAlpha * fade : 0};
            PlaceFeedSlot(slot, place, back, side);
            y += height + look.gap;
        }
        s_showing = count > 0;
    }

    int TakeChatScroll()
    {
        std::lock_guard<std::mutex> lock(g_chatMutex);
        int scroll = g_chatScroll;
        g_chatScroll = 0;
        return scroll;
    }

    void SetSpeedMult(TESObjectREFR* actor, int mult)
    {
        if (g_compiled && g_speedMult && actor && mult > 0)
            g_scripts->CallFunctionAlt(g_speedMult, actor, 1, static_cast<uint32_t>(mult));
    }

    void SetAnimOverride(TESObjectREFR* actor, const std::string& path, bool on)
    {
        std::string file = _strnicmp(path.c_str(), "meshes\\", 7) == 0 ? path.substr(7) : path;
        if (!g_console || !actor || file.empty() || file.find('"') != std::string::npos)
            return;
        std::string line = std::string("SetActorAnimationPath 0 ") + (on ? "1" : "0") + " \"" + file + "\"";
        if (g_console->version >= 3 && g_console->RunScriptLine2)
            g_console->RunScriptLine2(line.c_str(), actor, true);
    }

    void SetActorAlpha(TESObjectREFR* actor, float alpha)
    {
        if (g_compiled && g_actorAlpha && actor)
            g_scripts->CallFunctionAlt(g_actorAlpha, actor, 1, FloatArg(alpha));
    }

    uint8_t PlayerDisabledControls()
    {
        const void* player = Player();
        return player ? At<uint8_t>(player, layout::kPlayerDisabledControls) : 0;
    }

    int PlayerPerkRank(uint32_t perk)
    {
        int ranks = PerkRanks(perk);
        return ranks < 0 ? 0 : (ranks & 0xFF);
    }

    TESObjectREFR* KillerOf(TESObjectREFR* actor)
    {
        if (!IsActor(actor) || !IsDead(actor))
            return nullptr;
        return At<TESObjectREFR*>(actor, layout::kActorKiller);
    }

    bool IsCreatureType(TESObjectREFR* ref, int type)
    {
        NVSEArrayVarInterface::Element result;
        if (!g_compiled || !g_creatureType || !ref ||
            !g_scripts->CallFunction(g_creatureType, ref, nullptr, &result, 1, static_cast<uint32_t>(type)))
            return false;
        return result.GetNumber() != 0;
    }

    bool GlobalNumber(uint32_t global, float& value)
    {
        TESForm* form = LookupForm(global);
        if (!form || form->typeID != kFormType_TESGlobal)
            return false;
        value = static_cast<TESGlobal*>(form)->data;
        return true;
    }

    bool SetGlobalNumber(uint32_t global, float value)
    {
        TESForm* form = LookupForm(global);
        if (!form || form->typeID != kFormType_TESGlobal)
            return false;
        static_cast<TESGlobal*>(form)->data = value;
        return true;
    }

    void LevelUpNote(int action)
    {
        if (!g_compiled || !Player())
            return;
        if (action == 0 && g_noteInject)
            g_scripts->CallFunctionAlt(g_noteInject, Player(), 3, FloatArg(kPartyPerkRed[0]), FloatArg(kPartyPerkRed[1]),
                FloatArg(kPartyPerkRed[2]));
        else if (g_noteShow)
            g_scripts->CallFunctionAlt(g_noteShow, Player(), 1, static_cast<uint32_t>(action == 1 ? 1 : 0));
    }
}
