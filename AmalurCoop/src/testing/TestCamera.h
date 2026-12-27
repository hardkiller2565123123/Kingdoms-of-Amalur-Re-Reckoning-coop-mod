#pragma once
// Test builds only: a smooth scripted camera for filming. The game's Lua has
// whole numbers only, so paths are evaluated here and passed as floats.
#ifdef AMALUR_TEST_HOOKS
#include "engine/EngineRuntime.h"
#include "player/PositionTracker.h"
#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <array>
#include <sstream>
#include <string>
#include <vector>

namespace TestCamera
{
    struct Path
    {
        bool Active = false, Follow = false, Aimed = false;
        double Start = 0, Length = 1, Last = 0;
        std::vector<std::array<float, 6>> Points; // eye xyz, focus xyz
        std::array<double, 3> Anchor{}, Middle{}, Aim{};
    };
    inline Path path;
    inline double Now()
    {
        LARGE_INTEGER value, frequency; QueryPerformanceCounter(&value); QueryPerformanceFrequency(&frequency);
        return static_cast<double>(value.QuadPart) / frequency.QuadPart;
    }
    // "<seconds> <follow 0/1> ex ey ez fx fy fz ..."; "off" stops. With follow,
    // points are offsets from the smoothed local player position.
    inline void Set(const char* text)
    {
        path = {};
        std::istringstream input(text); int follow = 0;
        if (!(input >> path.Length >> follow)) return;
        std::array<float, 6> point{};
        while (input >> point[0] >> point[1] >> point[2] >> point[3] >> point[4] >> point[5]) path.Points.push_back(point);
        path.Follow = follow != 0; if (follow == 2) path.Start = -1; path.Active = !path.Points.empty() && path.Length > 0;
    }
    // "x y z": what a path with follow 2 is centred on; may change while it runs.
    inline void Aim(const char* text)
    {
        std::istringstream input(text); std::array<double, 3> aim{};
        if (input >> aim[0] >> aim[1] >> aim[2]) { path.Aim = aim; if (!path.Aimed) path.Anchor = path.Middle = aim; path.Aimed = true; }
    }
    inline void Tick()
    {
        if (!path.Active || !PositionTracker::HasPosition()) return;
        const auto now = Now(); const auto player = PositionTracker::GetPosition();
        const double at[3] = { player.X, player.Y, player.Z };
        if (path.Start < 0)
        {
            if (!path.Aimed) return;
            path.Start = path.Last = now;
        }
        else if (path.Start == 0) { path.Start = path.Last = now; for (int i = 0; i < 3; ++i) path.Anchor[i] = at[i]; }
        const double step = now - path.Last, blend = 1.0 - std::exp(-step * (path.Aimed ? 2.6 : 7.0)); path.Last = now;
        for (int i = 0; i < 3; ++i)
        {
            if (path.Aimed) path.Middle[i] += (path.Aim[i] - path.Middle[i]) * blend;
            path.Anchor[i] += ((path.Aimed ? path.Middle[i] : at[i]) - path.Anchor[i]) * blend;
        }
        const double u = (std::min)(1.0, (now - path.Start) / path.Length) * (path.Points.size() - 1);
        const int last = static_cast<int>(path.Points.size()) - 1, i = (std::min)(static_cast<int>(u), (std::max)(0, last - 1));
        const double t = u - i;
        const auto point = [&](int k) -> const std::array<float, 6>& { return path.Points[(std::clamp)(k, 0, last)]; };
        float out[6];
        for (int k = 0; k < 6; ++k)
        {
            const double a = point(i - 1)[k], b = point(i)[k], c = point(i + 1)[k], d = point(i + 2)[k];
            out[k] = static_cast<float>(0.5 * (2 * b + (c - a) * t + (2 * a - 5 * b + 4 * c - d) * t * t + (3 * b - a - 3 * c + d) * t * t * t) + (path.Follow ? path.Anchor[k % 3] : 0.0));
        }
        using SetFn = void(__stdcall*)(float, float, float, int, unsigned);
        reinterpret_cast<SetFn>(EngineRuntime::RuntimeAddress(0x00E22BF0))(out[0], out[1], out[2], 0, 0);
        reinterpret_cast<SetFn>(EngineRuntime::RuntimeAddress(0x00E22C70))(out[3], out[4], out[5], 0, 0);
    }
}
#endif
