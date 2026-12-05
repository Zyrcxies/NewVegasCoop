// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#pragma once

#include <cstdint>
#include <vector>

namespace coop { class Coop; }

namespace game
{
    class Notes
    {
    public:
        void Update(coop::Coop& coop, uint32_t now);
        void Reset() { m_nextLook = 0; }

    private:
        uint32_t m_nextLook = 0;
        uint32_t m_added = 0;
    };

    // the note ids in our player's Pip-Boy (PlayerCharacter::noteList)
    std::vector<uint32_t> PlayerNotes();
}
