// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.
// RemoveRefFromPathHandler (0x009E8690, vtable 0x010923EC slot +0x5C) takes only the first node of an actor out of
// other actors' avoid lists (handler+0x58); UpdateAvoidance (0x009E5AE0) can add one twice, and the leftover is
// used after the actor is deleted (UpdatePathingOrigin 0x009E6BA0). Every node is removed, on the main thread.

#include "game/path_avoid_fix.h"
#include "game/game.h"
#include "log.h"

#include <cstdint>
#include <windows.h>
#include "nvse/GameForms.h"
#include "nvse/GameObjects.h"

namespace game
{
    namespace
    {
        constexpr uintptr_t kRemoveRefSlot = 0x01092448;    // DetailedActorPathHandler vtable 0x010923EC + 0x5C
        constexpr uintptr_t kRemoveRefOriginal = 0x009E8690;
        constexpr uintptr_t kListRemoveMatching = 0x00905330;
        constexpr uintptr_t kHandlerReset = 0x009E68C0;         // DetailedActorPathHandler::Reset, thiscall
        constexpr uintptr_t kAvoidList = 0x58;

        struct Node { void* data; Node* next; };
        using RemoveRefFn = void(__thiscall*)(void* handler, void* ref);
        using ListRemoveFn = void(__thiscall*)(void* list, void* const* item);
        using ResetFn = void(__thiscall*)(void* handler);

        uintptr_t g_next = 0;
        uint32_t g_logged = 0;

        void __fastcall OnRemoveRef(void* handler, void* /*edx*/, void* ref)
        {
            reinterpret_cast<RemoveRefFn>(g_next)(handler, ref);
            if (!handler || !ref || !IsActor(static_cast<TESObjectREFR*>(ref)))
                return;
            auto* head = reinterpret_cast<Node*>(static_cast<uint8_t*>(handler) + kAvoidList);
            int left = 0, guard = 0;
            for (Node* n = head; n && guard < 4096; n = n->next, ++guard)
                if (n->data == ref)
                    ++left;
            if (!left)
                return;
            for (int i = 0; i < left; ++i)
            {
                void* item = ref;
                reinterpret_cast<ListRemoveFn>(kListRemoveMatching)(head, &item);
            }
            if (!head->data && !head->next)
                reinterpret_cast<ResetFn>(kHandlerReset)(handler);
            if (g_logged < 10)
            {
                ++g_logged;
                LOG_INFO("NPC paths: %08X was still in another actor's avoid list %d more time(s) after the game's "
                    "removal; removed (the game only removes the first)", static_cast<TESObjectREFR*>(ref)->refID,
                    left);
            }
        }
    }

    void InstallPathAvoidFix()
    {
        static bool s_done = false;
        if (s_done)
            return;
        s_done = true;
        auto* slot = reinterpret_cast<uintptr_t*>(kRemoveRefSlot);
        if (*slot != kRemoveRefOriginal)
        {
            LOG_WARN("NPC paths: the avoid-list removal is already replaced (%08X, another mod?); fix not installed",
                static_cast<uint32_t>(*slot));
            return;
        }
        DWORD old;
        if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old))
        {
            LOG_WARN("NPC paths: couldn't install the avoid-list fix");
            return;
        }
        g_next = *slot;
        InterlockedExchange(reinterpret_cast<volatile LONG*>(slot),
            static_cast<LONG>(reinterpret_cast<uintptr_t>(&OnRemoveRef)));
        VirtualProtect(slot, sizeof(*slot), old, &old);
        LOG_INFO("NPC paths: avoid-list fix installed (removed actors leave every avoid list, not just the first entry)");
    }
}
