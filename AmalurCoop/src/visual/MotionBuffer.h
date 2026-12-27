#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>

// Plays another machine's movement back at the pace it really happened.
//
// Positions arrive a few dozen times a second and never evenly spaced. Moving
// towards the newest one makes a character surge and slow with every packet.
// Here each position keeps the time it was captured, playback runs slightly
// behind the newest one, and its clock only ever speeds up or slows down gently.
class MotionBuffer
{
public:
    struct Pose { float Position[3]{}; float Rotation[4]{ 0, 0, 0, 1 }; bool HasRotation = false; };

    static std::int64_t Now()
    {
#ifdef AMALUR_MOTION_TEST_CLOCK
        return AMALUR_MOTION_TEST_CLOCK; // suites that step their own time
#else
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
    }

    void Clear() { *this = MotionBuffer{}; }
    bool Empty() const { return !m_count; }

    // captured: sender's clock. arrived: this machine's clock. Both microseconds.
    void Push(std::int64_t captured, std::int64_t arrived, const Pose& pose)
    {
        if (m_count)
        {
            const auto& last = m_samples[m_count - 1];
            const std::int64_t gap = captured - last.Time;
            if (gap <= 0 && gap > -10'000'000) return; // old or repeated
            const float seconds = static_cast<float>(gap) / 1e6f;
            float distance = 0;
            for (unsigned i = 0; i < 3; ++i) { const float d = pose.Position[i] - last.Value.Position[i]; distance += d * d; }
            // A sender that restarted, or a move no character can walk, starts over.
            if (gap <= 0 || distance > (300 + 2500 * seconds) * (300 + 2500 * seconds) || gap > 5'000'000) Clear();
            else if (gap > kPause)
            {
                // Nothing is sent while an actor stands still; it only started moving now.
                Sample rest = last; rest.Time = captured - m_interval; Append(rest);
            }
            else m_interval += (std::min)(gap, std::int64_t(150'000)) / 8 - m_interval / 8;
        }
        const std::int64_t offset = arrived - captured;
        if (!m_count) { m_offset = offset; m_jitter = 10'000; }
        else
        {
            const std::int64_t elapsed = (std::max)(std::int64_t(0), arrived - m_arrived);
            m_offset = offset < m_offset ? offset : m_offset + (std::min)(offset - m_offset, elapsed / 500);
            m_jitter = (std::max)((std::min)(offset - m_offset, std::int64_t(250'000)), m_jitter - elapsed / 50);
        }
        m_arrived = arrived;
        Append({ captured, pose });
    }

    // The pose to show now. False while nothing has arrived.
    bool Get(std::int64_t now, Pose& out)
    {
        if (!m_count) return false;
        const std::int64_t wanted = now - m_offset - (m_interval * 5 / 4 + m_jitter + 8'000);
        const std::int64_t elapsed = now - m_shown;
        const std::int64_t error = wanted - (m_play + elapsed);
        if (!m_playing || elapsed < 0 || elapsed > 1'000'000 || error > 500'000 || error < -500'000) m_play = wanted;
        else
        {
            const double rate = (std::max)(-0.10, (std::min)(0.10, static_cast<double>(error) / 300'000));
            m_play += elapsed + static_cast<std::int64_t>(static_cast<double>(elapsed) * rate);
        }
        m_playing = true; m_shown = now;

        if (m_count == 1 || m_play <= m_samples[0].Time) { out = m_samples[0].Value; return true; }
        std::size_t next = 1;
        while (next + 1 < m_count && m_samples[next].Time < m_play) ++next;
        const auto& a = m_samples[next - 1]; const auto& b = m_samples[next];
        // Past the newest position: carry on over one lost packet, then settle
        // back on the last place the sender really confirmed.
        const std::int64_t past = m_play - b.Time;
        const std::int64_t at = past <= kCarryOn ? m_play : b.Time + (std::max)(std::int64_t(0), kCarryOn - (past - kCarryOn) / 4);
        Blend(a.Value, b.Value, static_cast<float>(static_cast<double>(at - a.Time) / static_cast<double>(b.Time - a.Time)), out);
        return true;
    }

private:
    struct Sample { std::int64_t Time = 0; Pose Value{}; };
    static constexpr std::size_t kSamples = 16;
    static constexpr std::int64_t kPause = 500'000, kCarryOn = 40'000;

    void Append(const Sample& sample)
    {
        if (m_count == kSamples) { std::copy(m_samples + 1, m_samples + kSamples, m_samples); --m_count; }
        m_samples[m_count++] = sample;
    }

    static void Blend(const Pose& a, const Pose& b, float t, Pose& out)
    {
        out = b;
        for (unsigned i = 0; i < 3; ++i) out.Position[i] = a.Position[i] + (b.Position[i] - a.Position[i]) * t;
        if (!a.HasRotation || !b.HasRotation) return;
        t = (std::min)(t, 1.0f);
        float dot = 0, length = 0;
        for (unsigned i = 0; i < 4; ++i) dot += a.Rotation[i] * b.Rotation[i];
        for (unsigned i = 0; i < 4; ++i)
        {
            out.Rotation[i] = a.Rotation[i] + ((dot < 0 ? -b.Rotation[i] : b.Rotation[i]) - a.Rotation[i]) * t;
            length += out.Rotation[i] * out.Rotation[i];
        }
        if (length < 0.0001f) { std::copy(b.Rotation, b.Rotation + 4, out.Rotation); return; }
        for (auto& value : out.Rotation) value /= std::sqrt(length);
    }

    Sample m_samples[kSamples]{};
    std::size_t m_count = 0;
    std::int64_t m_offset = 0, m_jitter = 0, m_interval = 40'000, m_arrived = 0, m_play = 0, m_shown = 0;
    bool m_playing = false;
};
