#pragma once
#include <cstdint>
#include <vector>

namespace CharacterVisualRuntime
{
    // Why the last Apply failed, or empty.
    const char* WaitingFor();
    constexpr std::uint32_t RenderingTag = 0x00712123;
    bool Capture(std::vector<std::uint8_t>& output);
    bool Apply(std::uint32_t actorHandle, uintptr_t runtime,
        const std::vector<std::uint8_t>& bytes, bool& rebuilt); // rebuilt: a new body, so its motions start over
}
