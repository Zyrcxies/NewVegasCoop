// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#pragma once

#include "net/protocol.h"

#include <cstdint>
#include <map>
#include <string>

namespace coop { class Coop; }
class TESObjectREFR;
class TESForm;

namespace game
{
    class SharedMarkers
    {
    public:
        void Update(coop::Coop& coop, uint32_t now);
        void Reset();
        std::string Describe(const coop::Coop& coop) const;

    private:
        struct Shown
        {
            TESObjectREFR* ref = nullptr;
            TESForm* base = nullptr;
            std::string name;
            net::MapMarker at;
            bool onMap = false;
        };
        void Show(coop::Coop& coop, uint8_t player, const net::MapMarker& m);
        void Hide(Shown& s);

        uint32_t m_nextLook = 0;
        uint32_t m_seenChanges = ~0u;
        std::map<uint8_t, Shown> m_shown;
    };

    // our player's custom map marker (PlayerCharacter+0x6F4), not placed if there is none
    net::MapMarker PlayerMarker();
    bool PlaceMyMarker(float x, float y, float z);
    void ClearMyMarker();
}
