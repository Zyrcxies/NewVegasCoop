// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#include "game/npc_takes.h"

#include "coop/container_guard.h"
#include "game/addresses.h"
#include "game/game.h"
#include "log.h"

#include "nvse/GameObjects.h"
#include "nvse/GameForms.h"

#include <windows.h>

#include <atomic>
#include <cstring>

namespace game
{
    namespace
    {
        using ActivateFn = bool(__thiscall*)(TESObjectREFR* ref, TESObjectREFR* actor, int arg2, TESForm* item,
            int count);
        ActivateFn g_next = nullptr;
        coop::ContainerGuard g_inUse;
        std::atomic<uint32_t> g_stopped{0};
        std::atomic<uint32_t> g_lastKey{0}, g_lastTick{0};

        bool __fastcall CombatTake(TESObjectREFR* container, void*, TESObjectREFR* actor, int arg2, TESForm* item,
            int count)
        {
            uint32_t id = container ? container->refID : 0;
            if (!g_inUse.Holds(id))
                return g_next(container, actor, arg2, item, count);
            ++g_stopped;
            uint32_t who = actor ? actor->refID : 0, key = who ^ (id * 2654435761u), now = GetTickCount();
            if (g_lastKey.exchange(key) != key || now - g_lastTick.load() > 5000)
            {
                g_lastTick = now;
                LOG_INFO("Containers: %08X went to take %d of %08X out of %08X, which a player has open; not taken",
                    who, count, item ? item->refID : 0, id);
            }
            return false;
        }
    }

    bool InstallNpcTakeGuard()
    {
        if (g_next)
            return true;
        auto* p = reinterpret_cast<uint8_t*>(addr::kCombatTakeFromContainerCall);
        if (p[0] != 0xE8)
        {
            LOG_WARN("Containers: the game's call at %08X isn't as expected; NPCs may take from a container a player "
                "has open", static_cast<uint32_t>(addr::kCombatTakeFromContainerCall));
            return false;
        }
        int32_t rel;
        std::memcpy(&rel, p + 1, 4);
        uintptr_t target = addr::kCombatTakeFromContainerCall + 5 + rel;
        DWORD old;
        if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old))
            return false;
        g_next = reinterpret_cast<ActivateFn>(target);
        int32_t ours = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&CombatTake) -
            (addr::kCombatTakeFromContainerCall + 5));
        std::memcpy(p + 1, &ours, 4);
        VirtualProtect(p, 5, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, 5);
        if (target != addr::kRefActivate)
            LOG_INFO("Containers: another plugin hooks the game's call at %08X too; ours goes first and passes on",
                static_cast<uint32_t>(addr::kCombatTakeFromContainerCall));
        LOG_INFO("Containers: NPCs won't take items out of a container a player has open (hooked the combat AI's take)");
        return true;
    }

    void SetContainersInUse(const std::vector<uint32_t>& refs)
    {
        g_inUse.Set(refs);
    }

    uint32_t NpcTakesStopped()
    {
        return g_stopped.load();
    }
}
