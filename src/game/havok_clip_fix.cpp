// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.
// MobileObject::InitHavok (0x00930C70) asks the process for each animation slot's clip (vtable +0x6D0); one can be
// null, and GetModelFilePath (0x009611E0) reads through it. Patch at 0x00930E85: a null clip skips to the next
// slot (0x00930E41), otherwise the original call runs.

#include "game/havok_clip_fix.h"
#include "log.h"

#include <cstdint>
#include <cstring>
#include <windows.h>

namespace game
{
    namespace
    {
        constexpr uintptr_t kSite = 0x00930E85;
        constexpr uintptr_t kResume = 0x00930E8D;
        constexpr uintptr_t kNextSlot = 0x00930E41;
        constexpr uintptr_t kGetModelFilePath = 0x009611E0;
        const uint8_t kExpected[8] = {0x8B, 0x4D, 0xB0, 0xE8, 0x53, 0x03, 0x03, 0x00};
        volatile LONG g_skipped = 0;

        __declspec(naked) void ClipGuard()
        {
            __asm
            {
                mov ecx, [ebp - 0x50]
                test ecx, ecx
                jz skip
                mov eax, 0x009611E0
                call eax
                push 0x00930E8D
                ret
            skip:
                lock inc g_skipped
                push 0x00930E41
                ret
            }
        }
    }

    void InstallHavokClipFix()
    {
        static bool s_done = false;
        if (s_done)
            return;
        auto* site = reinterpret_cast<uint8_t*>(kSite);
        if (std::memcmp(site, kExpected, sizeof(kExpected)) != 0)
        {
            static int s_tries = 0;
            if (++s_tries >= 600)
            {
                s_done = true;
                LOG_WARN("Havok: the null-clip guard's spot isn't the game's own code (another mod?); not installed");
            }
            return;
        }
        s_done = true;
        DWORD old;
        if (!VirtualProtect(site, sizeof(kExpected), PAGE_EXECUTE_READWRITE, &old))
            return;
        site[0] = 0xE9;
        *reinterpret_cast<int32_t*>(site + 1) =
            static_cast<int32_t>(reinterpret_cast<uintptr_t>(&ClipGuard) - (kSite + 5));
        site[5] = site[6] = site[7] = 0x90;
        VirtualProtect(site, sizeof(kExpected), old, &old);
        FlushInstructionCache(GetCurrentProcess(), site, sizeof(kExpected));
        LOG_INFO("Havok: null-clip guard installed (cell loads skip an animation slot with no clip instead of crashing)");
    }

    uint32_t HavokClipSkips()
    {
        return static_cast<uint32_t>(g_skipped);
    }
}
