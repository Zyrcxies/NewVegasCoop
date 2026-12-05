// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#include "game/trade.h"

#include "coop/coop.h"
#include "game/standins.h"
#include "game/internal.h"

#include <algorithm>
#include <map>
#include <set>

namespace game
{
    namespace
    {
        constexpr uint32_t kTapMs = 400;
        constexpr uint32_t kOpenWaitMs = 3000;
        constexpr float kBelow = 3000;
        constexpr size_t kMaxBoxes = 64;

        Script* g_tradePlace = nullptr;
        Script* g_itemName = nullptr;
        TESForm* g_boxBase = nullptr;
        std::set<uint32_t> g_boxes;

        void CompileTradeScripts()
        {
            static bool s_tried = false;
            if (s_tried || !g_compiled)
                return;
            s_tried = true;
            g_tradePlace = Compile("trade box",
                "ref rBox\n"
                "float fZ\n"
                "Begin Function {rBox}\n"
                "  rBox.MoveTo player\n"
                "  set fZ to player.GetPos z\n"
                "  set fZ to fZ - " + std::to_string(static_cast<int>(kBelow)) + "\n"
                "  rBox.SetPos z fZ\n"
                "End\n");
            g_itemName = Compile("item name",
                "ref rItem\n"
                "string_var sName\n"
                "Begin Function {rItem}\n"
                "  let sName := GetName rItem\n"
                "  SetFunctionValue sName\n"
                "End\n");
        }

        TESForm* BoxBase()
        {
            if (g_boxBase)
                return g_boxBase;
            void* data = *reinterpret_cast<void**>(addr::kDataHandler);
            const auto* list = data ? At<const uint32_t*>(data, 0x04) : nullptr;   // DataHandler::boundObjectList
            const TESBoundObject* first = list ? reinterpret_cast<const TESBoundObject*>(list[1]) : nullptr;
            const TESForm* found = nullptr;
            int guard = 0;
            for (const TESBoundObject* o = first; o && guard < 1000000; o = o->next, ++guard)
                if (o->typeID == kFormType_TESObjectCONT && (o->refID >> 24) == 0 &&
                    !static_cast<const TESObjectCONT*>(static_cast<const TESForm*>(o))->scriptForm.script)
                {
                    found = o;
                    break;
                }
            NVSEArrayVarInterface::Element result;
            if (!found || !g_compiled || !Player() ||
                !g_scripts->CallFunction(g_clone, Player(), nullptr, &result, 1, found))
            {
                LOG_ERROR("Trade: no container to copy for the trade screen's box (%d objects looked at)", guard);
                return nullptr;
            }
            TESForm* copy = result.GetTESForm();
            if (!copy || copy->typeID != kFormType_TESObjectCONT)
                return nullptr;
            auto* box = static_cast<TESObjectCONT*>(copy);
            box->container.formCountList.m_listHead.data = nullptr;
            box->container.formCountList.m_listHead.next = nullptr;
            box->scriptForm.script = nullptr;
            box->flags = 0;
            g_boxBase = copy;
            LOG_INFO("Trade: the trade screen's box is a copy (%08X) of container %08X, emptied", copy->refID,
                found->refID);
            return g_boxBase;
        }

        std::vector<net::ItemCount> Read(TESObjectREFR* box, bool& ok)
        {
            std::vector<Item> items;
            ok = Contents(box, items);
            std::vector<net::ItemCount> out;
            for (const Item& i : items)
                out.push_back({i.id, i.count, i.health, i.mods});
            return out;
        }

        int32_t CountOf(const std::vector<net::ItemCount>& items, const net::ItemCount& kind)
        {
            int32_t n = 0;
            for (const net::ItemCount& i : items)
                if (i.SameKind(kind))
                    n += i.count;
            return n;
        }

        std::string Describe(const std::vector<net::ItemCount>& items)
        {
            if (items.empty())
                return "nothing";
            std::string name = ItemName(items[0].item);
            std::string out = items[0].count > 1 ? std::to_string(items[0].count) + " " + name : name;
            if (items.size() > 1)
                out += " and " + std::to_string(items.size() - 1) + " more kind" + (items.size() > 2 ? "s" : "") +
                    " of items";
            return out;
        }
    }

    TESObjectREFR* TradeBox(const char* title)
    {
        TESForm* base = BoxBase();
        if (!base || !Player())
            return nullptr;
        SetName(static_cast<TESObjectCONT*>(base)->name.name, title);
        CompileTradeScripts();
        NVSEArrayVarInterface::Element result;
        if (!g_tradePlace || !g_scripts->CallFunction(g_spawn, Player(), nullptr, &result, 1, base))
            return nullptr;
        TESForm* placed = result.GetTESForm();
        if (!placed || !placed->GetIsReference())
            return nullptr;
        auto* box = static_cast<TESObjectREFR*>(placed);
        g_scripts->CallFunctionAlt(g_tradePlace, Player(), 1, box);
        if (g_boxes.size() >= kMaxBoxes)
            g_boxes.erase(g_boxes.begin());
        g_boxes.insert(box->refID);
        return box;
    }

    bool IsTradeBox(uint32_t ref) { return ref && g_boxes.count(ref) != 0; }

    std::string ItemName(uint32_t formId)
    {
        TESForm* item = LookupForm(formId);
        if (item)
            CompileTradeScripts();
        NVSEArrayVarInterface::Element result;
        if (item && g_itemName && Player() &&
            g_scripts->CallFunction(g_itemName, Player(), nullptr, &result, 1, item) &&
            result.GetType() == NVSEArrayVarInterface::Element::kType_String && result.GetString() &&
            *result.GetString())
            return result.GetString();
        char id[16];
        std::snprintf(id, sizeof(id), "item %08X", formId);
        return id;
    }

    std::string Trade::Open(coop::Coop& coop, int playerId, uint32_t now)
    {
        if (m_to >= 0)
            return "a trade screen is open already";
        if (!coop.InGame() || playerId < 0 || playerId > 255 || !coop.Remotes().count(static_cast<uint8_t>(playerId)))
            return "no such player here";
        if (OpenContainer() || InDialogue())
            return "another screen is open";
        m_toName = coop.NameOf(static_cast<uint8_t>(playerId));
        std::string title = "Give to " + m_toName;
        TESObjectREFR* box = m_box ? LookupRef(m_box) : nullptr;
        if (box)
        {
            SetName(static_cast<TESObjectCONT*>(box->baseForm)->name.name, title.c_str());
            if (g_tradePlace)
                g_scripts->CallFunctionAlt(g_tradePlace, Player(), 1, box);
            LOG_WARN("Trade: our box %08X still holds items from last time; opened again with them", m_box);
        }
        else
            box = TradeBox(title.c_str());
        if (!box)
        {
            LOG_ERROR("Trade: couldn't make the trade screen's box");
            return "couldn't make the box";
        }
        m_box = box->refID;
        m_to = playerId;
        m_openedAt = now;
        m_seenOpen = false;
        Activate(box);
        LOG_INFO("Trade: trade screen opened for %s (player %d, box %08X)", m_toName.c_str(), playerId, m_box);
        return "opening \"" + title + "\"";
    }

    void Trade::Close(coop::Coop& coop)
    {
        int to = m_to;
        m_to = -1;
        TESObjectREFR* box = LookupRef(m_box);
        bool ok = false;
        std::vector<net::ItemCount> before = box ? Read(box, ok) : std::vector<net::ItemCount>{};
        if (!box || !ok)
        {
            LOG_ERROR("Trade: couldn't read our box %08X after %s's trade screen closed; left as it is", m_box,
                m_toName.c_str());
            return;
        }
        for (const net::ItemCount& i : before)
        {
            net::ItemCount out = i;
            out.count = -i.count;
            ChangeItem(box, out);
        }
        std::vector<net::ItemCount> after = Read(box, ok);
        if (!ok)
        {
            LOG_ERROR("Trade: couldn't read our box %08X again; its items stay in it (opened with the next trade "
                "screen)", m_box);
            return;
        }
        std::vector<net::ItemCount> give, keep;
        for (const net::ItemCount& i : before)
        {
            net::ItemCount taken = i;
            taken.count = i.count - CountOf(after, i);
            if (taken.count <= 0)
                continue;
            (net::IsSharedRef(taken.item) && !net::IsMadeWhilePlaying(taken.item) ? give : keep).push_back(taken);
        }
        if (!give.empty())
        {
            if (coop.GiveItems(static_cast<uint8_t>(to), give))
            {
                LOG_INFO("Trade: gave %s %zu kinds of items", m_toName.c_str(), give.size());
                Notify(("You gave " + m_toName + " " + Describe(give)).c_str());
            }
            else
            {
                LOG_WARN("Trade: %s isn't here; %zu kinds of items given back to us", m_toName.c_str(), give.size());
                Notify((m_toName + " isn't here: your items were given back").c_str());
                keep.insert(keep.end(), give.begin(), give.end());
            }
        }
        if (!keep.empty())
            LOG_INFO("Trade: %zu kinds of items back to us (made in this game, or nobody to give them to)",
                keep.size());
        for (const net::ItemCount& i : keep)
            ChangeItem(Player(), i);
        if (after.empty())
        {
            Remove(box);
            m_box = 0;
        }
        else
            LOG_ERROR("Trade: %zu kinds of items wouldn't come out of our box %08X; they stay in it (opened with the "
                "next trade screen)", after.size(), m_box);
    }

    void Trade::TakeGifts(coop::Coop& coop)
    {
        for (const coop::TradeGift& g : coop.TakeTradeGifts())
        {
            std::string who = coop.NameOf(g.from);
            std::vector<net::ItemCount> added;
            for (const net::ItemCount& i : g.items)
            {
                if (!IsItem(i.item))
                {
                    LOG_ERROR("Trade: %d of %08X from %s isn't an item in our game; not added", i.count, i.item,
                        who.c_str());
                    continue;
                }
                ChangeItem(Player(), i);
                added.push_back(i);
            }
            LOG_INFO("Trade: %zu kinds of items %s %s", added.size(), g.returned ? "given back: we gave them to" :
                "from", who.c_str());
            if (added.empty())
                continue;
            RefreshItemMenus();
            if (g.returned)
                Notify((who + " had left: " + Describe(added) + " given back to you").c_str());
            else
                Notify((who + " gave you " + Describe(added)).c_str());
        }
    }

    void Trade::Update(coop::Coop& coop, const StandIns& standIns, uint32_t now)
    {
        if (!coop.InGame() && m_to < 0 && m_tapFor < 0)
            return;
        bool pressed = IsControlPressed(layout::kControlActivate);
        if (pressed && !m_pressed)
            m_pressedAt = now;
        if (!pressed && m_pressed)
            m_heldMs = now - m_pressedAt;
        m_pressed = pressed;

        for (uint32_t ref : TakeStandInUses())
        {
            int id = standIns.PlayerIdOf(LookupRef(ref));
            auto remote = id >= 0 ? coop.Remotes().find(static_cast<uint8_t>(id)) : coop.Remotes().end();
            if (!coop.InGame() || remote == coop.Remotes().end() || remote->second.Downed() || m_to >= 0)
                continue;
            if (!pressed && m_heldMs > kTapMs)
                continue;
            m_tapFor = id;
            m_tapAt = now;
        }
        if (m_tapFor >= 0)
        {
            if (!pressed)
            {
                int id = m_tapFor;
                m_tapFor = -1;
                LOG_INFO("Trade: we used %s's character: %s", coop.NameOf(static_cast<uint8_t>(id)).c_str(),
                    Open(coop, id, now).c_str());
            }
            else if (now - m_pressedAt > kTapMs || now - m_tapAt > kOpenWaitMs)
                m_tapFor = -1;
        }

        if (m_to >= 0)
        {
            TESObjectREFR* open = OpenContainer();
            if (open && RefId(open) == m_box)
                m_seenOpen = true;
            else if (m_seenOpen || now - m_openedAt > kOpenWaitMs)
            {
                if (!m_seenOpen)
                    LOG_WARN("Trade: the trade screen for %s didn't open", m_toName.c_str());
                Close(coop);
            }
        }
        TakeGifts(coop);
    }
}
