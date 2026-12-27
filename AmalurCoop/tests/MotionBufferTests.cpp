#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <deque>
#include <random>
#include <vector>
#include "../src/visual/MotionBuffer.h"

struct Result { double Mean, Spread, Least, Most, Lag; };
// A hero walks at 240 units a second; packets are late, lost and unevenly sent.
static Result Run(bool chase, double delayMs, double jitterMs, double loss, unsigned seed)
{
    std::mt19937 random(seed); std::uniform_real_distribution<double> unit(0, 1);
    struct Flight { std::int64_t Arrive, Captured; float X; }; std::deque<Flight> line;
    MotionBuffer buffer; std::vector<double> steps; double shown = 0, lag = 0; std::int64_t nextSend = 0; float target = 0; bool any = false; double chased = 0;
    const std::int64_t clocks = 987'654'321; // the two machines' clocks are unrelated
    for (std::int64_t t = 0; t < 12'000'000; t += 16'667)
    {
        const float x = static_cast<float>(t * 240e-6);
        if (t >= nextSend)
        {
            nextSend = t + 33'000;
            if (unit(random) >= loss) line.push_back({ t + static_cast<std::int64_t>((delayMs + unit(random) * jitterMs) * 1000), t, x });
        }
        for (auto it = line.begin(); it != line.end();)
        {
            if (it->Arrive > t) { ++it; continue; }
            MotionBuffer::Pose pose{}; pose.Position[0] = it->X; pose.HasRotation = true;
            buffer.Push(it->Captured + clocks, t, pose); target = (std::max)(target, it->X); any = true; it = line.erase(it);
        }
        if (!any) continue;
        double now = 0;
        if (chase) { chased += (target - chased) * (1 - std::exp(-16.667 / 60)); now = chased; }
        else { MotionBuffer::Pose pose{}; assert(buffer.Get(t, pose)); now = pose.Position[0]; }
        if (t > 3'000'000) { steps.push_back(now - shown); lag += x - now; }
        shown = now;
    }
    Result r{ 0, 0, 1e9, -1e9, lag / steps.size() / 240 * 1000 };
    for (double s : steps) { r.Mean += s / steps.size(); r.Least = (std::min)(r.Least, s); r.Most = (std::max)(r.Most, s); }
    for (double s : steps) r.Spread += (s - r.Mean) * (s - r.Mean) / steps.size();
    r.Spread = std::sqrt(r.Spread); return r;
}

int main()
{
    const struct { const char* Name; double Delay, Jitter, Loss, Limit; } lines[]{
        { "same PC", 1, 2, 0, .03 }, { "good internet", 30, 10, .005, .06 }, { "average", 60, 25, .03, .12 }, { "poor", 100, 60, .08, .35 } };
    for (const auto& line : lines)
    {
        const auto old = Run(true, line.Delay, line.Jitter, line.Loss, 7), now = Run(false, line.Delay, line.Jitter, line.Loss, 7);
        std::printf("%-14s before: spread %4.0f%% steps %.1f to %.1f, %3.0f ms behind | now: spread %4.1f%% steps %.1f to %.1f, %3.0f ms behind\n", line.Name,
            100 * old.Spread / old.Mean, old.Least, old.Most, old.Lag, 100 * now.Spread / now.Mean, now.Least, now.Most, now.Lag);
        assert(now.Spread / now.Mean < line.Limit); assert(now.Least > -.5);
    }
    // A teleport is shown at once instead of sliding across the map.
    MotionBuffer buffer; MotionBuffer::Pose pose{}, out{};
    for (int i = 0; i < 10; ++i) { pose.Position[0] = i * 8.f; buffer.Push(i * 33'000 + 1, i * 33'000 + 1, pose); buffer.Get(i * 33'000 + 1, out); }
    pose.Position[0] = 9000; buffer.Push(330'001, 330'001, pose); assert(buffer.Get(330'002, out) && out.Position[0] == 9000);
    // An enemy that stood still for a while starts walking without a jump.
    buffer.Clear(); pose.Position[0] = 0; buffer.Push(1, 1, pose);
    for (std::int64_t t = 1; t < 1'500'000; t += 16'667) buffer.Get(t, out);
    float before = out.Position[0], most = 0;
    for (std::int64_t t = 1'500'000; t < 2'500'000; t += 16'667)
    {
        if ((t - 1'500'000) % 33'334 == 0) { pose.Position[0] = (t - 1'500'000) * 240e-6f; buffer.Push(t, t, pose); }
        buffer.Get(t, out); most = (std::max)(most, out.Position[0] - before); before = out.Position[0];
    }
    assert(most < 12);
    // Old packets change nothing, a silent line does not run away.
    buffer.Push(5, 2'600'000, pose); for (std::int64_t t = 2'500'000; t < 3'400'000; t += 16'667) buffer.Get(t, out);
    assert(out.Position[0] == pose.Position[0]);
    // An enemy walks and stops; the stop is confirmed once. It never slides past.
    buffer.Clear(); most = 0;
    for (std::int64_t t = 1; t < 2'000'000; t += 16'667)
    {
        const bool walking = t < 1'000'000;
        if ((t / 16'667) % 2 == 0 && t < 1'050'000) { pose.Position[0] = (walking ? t : 1'000'000) * 240e-6f; buffer.Push(t, t, pose); }
        if (buffer.Get(t, out)) most = (std::max)(most, out.Position[0]);
    }
    assert(most <= 240.01f && out.Position[0] == pose.Position[0]);
    std::puts("PASS: steady playback, teleport, start from rest, silent line, stopping");
}
