// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.
// the player's notes: a list at PlayerCharacter+0x5E4; PlayerCharacter::AddNote 0x00966A70 adds one with its message

#include "game/notes.h"
#include "coop/clock.h"
#include "coop/coop.h"
#include "game/addresses.h"
#include "game/game.h"
#include "log.h"

#include <algorithm>
#include <string>
#include <windows.h>
#include "nvse/GameForms.h"
#include "nvse/GameObjects.h"

namespace game
{
    namespace
    {
        constexpr uint32_t kLookEveryMs = 2000;
        constexpr uintptr_t kPlayerNoteList = 0x5E4;
        constexpr uintptr_t kAddNote = 0x00966A70;     // PlayerCharacter::AddNote(BGSNote*, bool)
        constexpr int kQuietAbove = 2;

        struct ListNode { void* data; ListNode* next; };

        ListNode* NoteList()
        {
            TESObjectREFR* player = Player();
            return player ? reinterpret_cast<ListNode*>(reinterpret_cast<uint8_t*>(player) + kPlayerNoteList) : nullptr;
        }

        bool HasNote(void* note)
        {
            for (ListNode* n = NoteList(); n; n = n->next)
                if (n->data == note)
                    return true;
            return false;
        }

        bool AddQuietly(void* note)
        {
            ListNode* head = NoteList();
            if (!head)
                return false;
            if (!head->data)
            {
                head->data = note;
                return true;
            }
            auto* node = static_cast<ListNode*>(reinterpret_cast<void*(__cdecl*)(uint32_t)>(addr::kFormHeapAllocate)(
                sizeof(ListNode)));
            if (!node)
                return false;
            *node = *head;
            head->data = note;
            head->next = node;
            return true;
        }
    }

    std::vector<uint32_t> PlayerNotes()
    {
        std::vector<uint32_t> out;
        int guard = 0;
        for (ListNode* n = NoteList(); n && guard < 4096; n = n->next, ++guard)
            if (n->data)
                if (uint32_t id = reinterpret_cast<TESForm*>(n->data)->refID; id && !net::IsMadeWhilePlaying(id))
                    out.push_back(id);
        return out;
    }

    void Notes::Update(coop::Coop& coop, uint32_t now)
    {
        if (!coop.InGame() || !coop::IsDue(now, m_nextLook))
            return;
        m_nextLook = now + kLookEveryMs;
        if (!Player())
            return;

        std::vector<coop::Coop::HeardNote> heard = coop.TakeHeardNotes();
        std::vector<std::pair<TESForm*, uint8_t>> missing;
        for (const coop::Coop::HeardNote& h : heard)
        {
            TESForm* note = LookupForm(h.note);
            if (note && note->typeID == kFormType_BGSNote && !HasNote(note) &&
                std::none_of(missing.begin(), missing.end(), [&](const auto& m) { return m.first == note; }))
                missing.push_back({note, h.from});
        }
        if (missing.size() > static_cast<size_t>(kQuietAbove))
        {
            size_t added = 0;
            for (const auto& [note, from] : missing)
                added += AddQuietly(note) ? 1 : 0;
            m_added += static_cast<uint32_t>(added);
            LOG_INFO("Notes: %zu shared by the others added quietly", added);
            Notify(("Co-op: " + std::to_string(added) + " notes from the others added to your Pip-Boy").c_str(), 4);
        }
        else
            for (const auto& [note, from] : missing)
            {
                reinterpret_cast<void(__thiscall*)(void*, void*, bool)>(kAddNote)(Player(), note, false);
                ++m_added;
                LOG_INFO("Notes: %08X shared by %s added", note->refID, coop.NameOf(from).c_str());
            }

        coop.ShareMyNotes(PlayerNotes());
    }
}
