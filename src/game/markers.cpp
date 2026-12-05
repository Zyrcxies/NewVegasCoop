// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.
// Custom map markers: the game keeps one per player at PlayerCharacter+0x6F4 (a TESObjectREFR*), made by
// PlaceMarker 0x00952E60 and deleted by 0x00952F90. The others' are references of our own (in no cell's list),
// shown on the Pip-Boy map with JIP's AddRefMapMarker.

#include "game/markers.h"
#include "config.h"
extern Config g_config;
#include "coop/clock.h"
#include "coop/coop.h"
#include "game/game.h"
#include "game/internal.h"
#include "log.h"

#include <cstdio>
#include <windows.h>
#include "nvse/GameForms.h"
#include "nvse/GameObjects.h"

namespace game
{
    namespace
    {
        constexpr uint32_t kLookEveryMs = 1000;
        constexpr uintptr_t kPlayerCustomMarker = 0x6F4;
        constexpr uintptr_t kPlaceMarker = 0x00952E60;          // PlayerCharacter::PlaceMarker(NiPoint3, TESForm*)
        constexpr uintptr_t kRemoveMarker = 0x00952F90;
        constexpr uintptr_t kRefConstruct = 0x0055A2F0;         // TESObjectREFR::TESObjectREFR()
        constexpr uintptr_t kRefSetBase = 0x00575690;           // TESObjectREFR::SetObjectReference(TESBoundObject*)
        constexpr uintptr_t kWorldPersistentCell = 0x005F36F0;  // TESWorldSpace::GetPersistentCell()
        constexpr uintptr_t kCreateFormInstance = 0x00465110;
        constexpr size_t kRefSize = 0x68;

        struct Point3 { float x, y, z; };

        TESObjectREFR*& MarkerSlot(TESObjectREFR* player)
        {
            return *reinterpret_cast<TESObjectREFR**>(reinterpret_cast<uint8_t*>(player) + kPlayerCustomMarker);
        }

        TESObjectCELL* CellOf(uint32_t space)
        {
            TESForm* form = LookupForm(space);
            if (!form)
                return nullptr;
            if (form->typeID == kFormType_TESObjectCELL)
                return static_cast<TESObjectCELL*>(form);
            if (form->typeID == kFormType_TESWorldSpace)
                return reinterpret_cast<TESObjectCELL*(__thiscall*)(TESForm*)>(kWorldPersistentCell)(form);
            return nullptr;
        }

        TESObjectREFR* MakeRef()
        {
            void* memory = reinterpret_cast<void*(__cdecl*)(uint32_t)>(addr::kFormHeapAllocate)(kRefSize);
            if (!memory)
                return nullptr;
            return reinterpret_cast<TESObjectREFR*(__thiscall*)(void*)>(kRefConstruct)(memory);
        }

        TESForm* MakeBase()
        {
            TESForm* base = reinterpret_cast<TESForm*(__cdecl*)(uint8_t)>(kCreateFormInstance)(kFormType_TESObjectACTI);
            return base && base->typeID == kFormType_TESObjectACTI ? base : nullptr;
        }

        std::string Where(const net::MapMarker& m)
        {
            if (!m.placed)
                return "none";
            char text[96];
            std::snprintf(text, sizeof(text), "%08X (%.0f, %.0f, %.0f)", m.space, m.x, m.y, m.z);
            return text;
        }
    }

    net::MapMarker PlayerMarker()
    {
        net::MapMarker out;
        TESObjectREFR* player = Player();
        TESObjectREFR* ref = player ? MarkerSlot(player) : nullptr;
        if (!ref || !ref->parentCell)
            return out;
        const TESObjectCELL* cell = ref->parentCell;
        out.space = cell->worldSpace ? cell->worldSpace->refID : cell->refID;
        out.x = ref->posX;
        out.y = ref->posY;
        out.z = ref->posZ;
        out.placed = out.space != 0;
        return out;
    }

    bool PlaceMyMarker(float x, float y, float z)
    {
        TESObjectREFR* player = Player();
        if (!player || !player->parentCell)
            return false;
        TESObjectCELL* cell = player->parentCell;
        TESForm* space = cell->worldSpace ? static_cast<TESForm*>(cell->worldSpace) : static_cast<TESForm*>(cell);
        reinterpret_cast<void(__thiscall*)(TESObjectREFR*, Point3, TESForm*)>(kPlaceMarker)(player, Point3{x, y, z},
            space);
        return MarkerSlot(player) != nullptr;
    }

    void ClearMyMarker()
    {
        if (TESObjectREFR* player = Player(); player && MarkerSlot(player))
            reinterpret_cast<void(__thiscall*)(TESObjectREFR*)>(kRemoveMarker)(player);
    }

    void SharedMarkers::Reset()
    {
        m_nextLook = 0;
        m_seenChanges = ~0u;
        for (auto& [_, s] : m_shown)
            s.onMap = false;
    }

    void SharedMarkers::Hide(Shown& s)
    {
        if (s.onMap && s.ref)
            SetRefMapMarker(s.ref, false);
        s.onMap = false;
        s.at = net::MapMarker{};
    }

    void SharedMarkers::Show(coop::Coop& coop, uint8_t player, const net::MapMarker& m)
    {
        Shown& s = m_shown[player];
        if (s.onMap && s.at.SamePlace(m))
            return;
        TESObjectCELL* cell = CellOf(m.space);
        if (!cell)
        {
            LOG_WARN("Map: %s's custom marker is in %08X, which isn't a worldspace or cell we have; not shown",
                coop.NameOf(player).c_str(), m.space);
            Hide(s);
            return;
        }
        if (!s.base)
            s.base = MakeBase();
        if (!s.ref)
            s.ref = MakeRef();
        if (!s.base || !s.ref)
        {
            LOG_ERROR("Map: couldn't make a marker for %s's custom marker", coop.NameOf(player).c_str());
            return;
        }
        std::string name = coop.NameOf(player) + "'s marker";
        if (name != s.name)
        {
            SetName(static_cast<TESObjectACTI*>(s.base)->fullName.name, name.c_str());
            s.name = name;
        }
        reinterpret_cast<void(__thiscall*)(TESObjectREFR*, TESForm*)>(kRefSetBase)(s.ref, s.base);
        s.ref->posX = m.x;
        s.ref->posY = m.y;
        s.ref->posZ = m.z;
        s.ref->parentCell = cell;
        if (!s.onMap)
            SetRefMapMarker(s.ref, true);
        s.onMap = true;
        s.at = m;
        LOG_INFO("Map: showing %s's custom marker at %s", coop.NameOf(player).c_str(), Where(m).c_str());
    }

    void SharedMarkers::Update(coop::Coop& coop, uint32_t now)
    {
        if (!coop.InGame())
        {
            for (auto& [_, s] : m_shown)
                if (s.onMap)
                    Hide(s);
            return;
        }
        if (!coop::IsDue(now, m_nextLook))
            return;
        m_nextLook = now + kLookEveryMs;
        if (!Player())
            return;
        coop.ShareMyMarker(PlayerMarker());
        if (!g_config.showFriendsMarkers)
        {
            for (auto& [_, s] : m_shown)
                if (s.onMap)
                    Hide(s);
            m_seenChanges = 0;
            return;
        }
        if (coop.MarkerChanges() == m_seenChanges)
            return;
        m_seenChanges = coop.MarkerChanges();
        const auto& markers = coop.Markers();
        for (auto& [player, s] : m_shown)
            if (s.onMap && !markers.count(player))
            {
                Hide(s);
                LOG_INFO("Map: %s's custom marker no longer shown", coop.NameOf(player).c_str());
            }
        for (const auto& [player, m] : markers)
            Show(coop, player, m);
    }

    std::string SharedMarkers::Describe(const coop::Coop& coop) const
    {
        std::string out = "ours: " + Where(PlayerMarker());
        if (coop.MyMarker().placed || PlayerMarker().placed)
            out += coop.MyMarker().SamePlace(PlayerMarker()) ? " (sent)" : " (not sent yet)";
        for (const auto& [player, m] : coop.Markers())
        {
            auto it = m_shown.find(player);
            bool shown = it != m_shown.end() && it->second.onMap && it->second.at.SamePlace(m);
            out += "; " + coop.NameOf(player) + ": " + Where(m) + (shown ? " shown" : " not shown yet");
        }
        if (coop.Markers().empty())
            out += "; others: none";
        return out;
    }
}
