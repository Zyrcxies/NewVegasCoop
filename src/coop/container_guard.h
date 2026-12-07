// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace coop
{
    inline std::vector<uint32_t> ContainersInUse(uint32_t ours, const std::vector<uint32_t>& friends, size_t max)
    {
        std::vector<uint32_t> out;
        auto add = [&](uint32_t ref) {
            if (ref && out.size() < max && std::find(out.begin(), out.end(), ref) == out.end())
                out.push_back(ref);
        };
        add(ours);
        for (uint32_t ref : friends)
            add(ref);
        return out;
    }

    class ContainerGuard
    {
    public:
        static constexpr size_t kMax = 8;

        void Set(const std::vector<uint32_t>& refs)
        {
            for (size_t i = 0; i < kMax; ++i)
                m_refs[i].store(i < refs.size() ? refs[i] : 0, std::memory_order_relaxed);
        }

        bool Holds(uint32_t ref) const
        {
            if (!ref)
                return false;
            for (const std::atomic<uint32_t>& r : m_refs)
                if (r.load(std::memory_order_relaxed) == ref)
                    return true;
            return false;
        }

    private:
        std::atomic<uint32_t> m_refs[kMax] = {};
    };
}
