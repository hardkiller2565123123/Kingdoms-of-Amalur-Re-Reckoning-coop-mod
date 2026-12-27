#pragma once

#include <cstdint>
#include <string>

namespace PositionTracker
{
    struct Vec3
    {
        float X = 0.0f;
        float Y = 0.0f;
        float Z = 0.0f;
    };

    void Initialize();
    void Shutdown();
    void Update();

    bool HasPosition();
    Vec3 GetPosition();
    // When that position was read, in MotionBuffer::Now() microseconds.
    Vec3 GetPosition(std::int64_t& capturedUs);
    int GetConfidence();
    std::string GetStatusText();

    uintptr_t GetPlayerManager();
    uintptr_t GetPlayerContext();
    uintptr_t FindPlayerContextByIndex(int playerIndex);
    uint32_t GetObjectHandle();
    uint32_t GetDefinitionHandle();
    uint32_t GetPlayerSetupValue();
    uintptr_t GetRuntimeObject();
    uintptr_t GetTransformComponent();
}
