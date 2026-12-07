// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#pragma once

#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace coop
{
    inline constexpr const char* kRtmPauseKeys[] = {"bPauseContainers", "bPauseBarter", "bPauseServiceRepair",
        "bPauseRecipeMenu", "bPauseLockPickMenu", "bPauseComputerMenu", "bPauseCompanionWheel", "bPausePipBoy",
        "bPauseDialogue", "bPauseVATS"};

    namespace rtm_detail
    {
        inline std::string_view Trim(std::string_view s)
        {
            while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
                s.remove_prefix(1);
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
                s.remove_suffix(1);
            return s;
        }

        inline bool SameNoCase(std::string_view a, std::string_view b)
        {
            return a.size() == b.size() && _strnicmp(a.data(), b.data(), a.size()) == 0;
        }

        inline bool ReadsAsTrue(std::string_view v)
        {
            if (v.empty())
                return false;
            switch (v[0])
            {
            case 't': case 'T': case 'y': case 'Y': case '1': return true;
            case 'o': case 'O': return v.size() > 1 && (v[1] == 'n' || v[1] == 'N');
            default: return false;
            }
        }

        inline const char* PauseKey(std::string_view key)
        {
            for (const char* k : kRtmPauseKeys)
                if (SameNoCase(key, k))
                    return k;
            return nullptr;
        }

        template <class F> void EachLine(std::string_view text, F&& line)
        {
            size_t start = 0;
            while (start < text.size())
            {
                size_t end = text.find('\n', start);
                if (end == std::string_view::npos)
                    end = text.size();
                line(text.substr(start, end - start), start);
                start = end + 1;
            }
        }
    }

    inline std::vector<std::string> RtmPausingMenus(std::string_view ini)
    {
        using namespace rtm_detail;
        if (ini.size() >= 3 && std::memcmp(ini.data(), "\xEF\xBB\xBF", 3) == 0)
            ini.remove_prefix(3);
        bool on[std::size(kRtmPauseKeys)] = {};
        bool inMenus = false;
        EachLine(ini, [&](std::string_view line, size_t) {
            line = Trim(line);
            if (line.empty() || line[0] == ';' || line[0] == '#')
                return;
            if (line[0] == '[')
            {
                size_t close = line.find(']');
                inMenus = close != std::string_view::npos && SameNoCase(Trim(line.substr(1, close - 1)), "Menus");
                return;
            }
            size_t eq = line.find('=');
            if (!inMenus || eq == std::string_view::npos)
                return;
            if (const char* key = PauseKey(Trim(line.substr(0, eq))))
                for (size_t i = 0; i < std::size(kRtmPauseKeys); ++i)
                    if (kRtmPauseKeys[i] == key)
                        on[i] = ReadsAsTrue(Trim(line.substr(eq + 1)));
        });
        std::vector<std::string> keys;
        for (size_t i = 0; i < std::size(kRtmPauseKeys); ++i)
            if (on[i])
                keys.push_back(kRtmPauseKeys[i]);
        return keys;
    }

    inline std::string RtmMenusInWords(const std::vector<std::string>& keys)
    {
        static constexpr const char* kWords[][2] = {{"bPauseContainers", "containers"}, {"bPauseBarter", "trading"},
            {"bPauseServiceRepair", "repairs"}, {"bPauseRecipeMenu", "crafting"},
            {"bPauseLockPickMenu", "lockpicking"}, {"bPauseComputerMenu", "terminals"},
            {"bPauseCompanionWheel", "the companion wheel"}, {"bPausePipBoy", "the Pip-Boy"},
            {"bPauseDialogue", "conversations"}, {"bPauseVATS", "VATS"}};
        std::string words;
        for (size_t i = 0; i < keys.size(); ++i)
        {
            std::string word = keys[i];
            for (const auto& w : kWords)
                if (keys[i] == w[0])
                    word = w[1];
            words += (i == 0 ? "" : i + 1 == keys.size() ? " and " : ", ") + word;
        }
        return words;
    }

    inline std::string RtmTurnOffPausing(std::string_view ini)
    {
        using namespace rtm_detail;
        std::string out;
        out.reserve(ini.size());
        size_t from = 0;
        bool inMenus = false;
        const size_t bom = ini.size() >= 3 && std::memcmp(ini.data(), "\xEF\xBB\xBF", 3) == 0 ? 3 : 0;
        EachLine(ini.substr(bom), [&](std::string_view raw, size_t offset) {
            offset += bom;
            std::string_view line = Trim(raw);
            if (line.empty() || line[0] == ';' || line[0] == '#')
                return;
            if (line[0] == '[')
            {
                size_t close = line.find(']');
                inMenus = close != std::string_view::npos && SameNoCase(Trim(line.substr(1, close - 1)), "Menus");
                return;
            }
            size_t eq = raw.find('=');
            if (!inMenus || eq == std::string_view::npos || !PauseKey(Trim(raw.substr(0, eq))))
                return;
            std::string_view value = Trim(raw.substr(eq + 1));
            if (!ReadsAsTrue(value))
                return;
            const size_t valueAt = offset + static_cast<size_t>(value.data() - raw.data());
            out.append(ini.substr(from, valueAt - from));
            out += '0';
            from = valueAt + value.size();
        });
        out.append(ini.substr(from));
        return out;
    }
}
