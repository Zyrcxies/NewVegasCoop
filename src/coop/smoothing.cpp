// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#include "coop/smoothing.h"

#include <cmath>

namespace coop
{
    namespace
    {
        constexpr float kPi = 3.14159265f;

        float LerpAngle(float a, float b, float t)
        {
            float d = std::fmod(b - a, 2 * kPi);
            if (d > kPi) d -= 2 * kPi;
            if (d < -kPi) d += 2 * kPi;
            float r = std::fmod(a + d * t, 2 * kPi);
            return r < 0 ? r + 2 * kPi : r;
        }
    }

    void Smoother::Add(uint32_t senderMs, const Pose& pose, uint32_t localMs)
    {
        if (m_count > 0 && static_cast<int32_t>(senderMs - m_snaps[m_count - 1].senderMs) <= 0)
            return;
        m_heardAt = localMs ? localMs : 1;

        int32_t offset = static_cast<int32_t>(localMs - senderMs);
        if (!m_hasOffset || offset < m_offset)
            m_offset = offset;
        else if (offset > m_offset)
            ++m_offset;
        if (m_count > 0 && m_hasOffset)
        {
            uint32_t gap = senderMs - m_snaps[m_count - 1].senderMs;
            if (gap > 0 && gap <= 250)
                m_interval += (static_cast<float>(gap) - m_interval) * 0.1f;
        }
        float late = static_cast<float>(offset - m_offset);
        if (late > m_jitter)
            m_jitter += (late - m_jitter) * 0.5f;
        else
            m_jitter *= 0.99f;
        float want = m_interval + 1.5f * m_jitter + 10.0f;
        want = want < kDelayMs ? static_cast<float>(kDelayMs) : want > kMaxDelayMs ? static_cast<float>(kMaxDelayMs) : want;
        if (want > m_delay)
            m_delay = m_delay + 5.0f < want ? m_delay + 5.0f : want;
        else
            m_delay = m_delay - 1.0f > want ? m_delay - 1.0f : want;
        m_hasOffset = true;

        if (m_count == kMaxSnaps)
        {
            for (size_t i = 1; i < kMaxSnaps; ++i)
                m_snaps[i - 1] = m_snaps[i];
            --m_count;
        }
        m_snaps[m_count++] = Snap{senderMs, pose};
    }

    bool Smoother::Sample(uint32_t localMs, Pose& out) const
    {
        if (m_count == 0)
            return false;

        uint32_t target = localMs - DelayMs() - static_cast<uint32_t>(m_offset);
        auto before = [target](uint32_t t) { return static_cast<int32_t>(t - target) <= 0; };

        if (!before(m_snaps[0].senderMs))
        {
            out = m_snaps[0].pose;
            return true;
        }
        for (size_t i = 1; i < m_count; ++i)
        {
            const Snap& a = m_snaps[i - 1];
            const Snap& b = m_snaps[i];
            if (before(b.senderMs))
                continue;
            if (a.pose.space != b.pose.space)
            {
                out = a.pose;
                return true;
            }
            float t = static_cast<float>(target - a.senderMs) / static_cast<float>(b.senderMs - a.senderMs);
            out.space = a.pose.space;
            out.x = a.pose.x + (b.pose.x - a.pose.x) * t;
            out.y = a.pose.y + (b.pose.y - a.pose.y) * t;
            out.z = a.pose.z + (b.pose.z - a.pose.z) * t;
            out.heading = LerpAngle(a.pose.heading, b.pose.heading, t);
            out.pitch = a.pose.pitch + (b.pose.pitch - a.pose.pitch) * t;
            out.flags = a.pose.flags;
            out.moves = a.pose.moves;
            out.runSpeed = a.pose.runSpeed;
            return true;
        }
        const Snap& b = m_snaps[m_count - 1];
        out = b.pose;
        uint32_t past = target - b.senderMs;
        if (m_count >= 2 && past <= kMaxExtrapolateMs)
        {
            const Snap& a = m_snaps[m_count - 2];
            uint32_t span = b.senderMs - a.senderMs;
            if (a.pose.space == b.pose.space && span > 0 && span <= 300)
            {
                float t = static_cast<float>(past) / static_cast<float>(span);
                out.x = b.pose.x + (b.pose.x - a.pose.x) * t;
                out.y = b.pose.y + (b.pose.y - a.pose.y) * t;
                out.z = b.pose.z + (b.pose.z - a.pose.z) * t;
            }
        }
        return true;
    }
}
