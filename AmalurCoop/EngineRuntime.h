#pragma once

#include <cstddef>
#include <cstdint>

namespace EngineRuntime
{
    // D3FC20 passes LEA ECX,[actorState+44]. This is an embedded controller.
    constexpr uintptr_t ActorStateController(uintptr_t entry) { return entry ? entry + 0x44 : 0; }
    uintptr_t RuntimeAddress(uintptr_t idaAddress);
    uintptr_t GetRuntimeRoot();
    uintptr_t ResolveActorHandle(std::uint32_t handle);
    uintptr_t GetComponent(uintptr_t runtimeObject, unsigned int componentId, bool requireActive = true);
    std::uint32_t GetActorDefinitionHandle(uintptr_t runtimeObject);
    std::uint32_t GetActorSpaceKey(std::uint32_t actorHandle);
    uintptr_t GetPersistentActorTable(std::uint32_t& count);
    bool GetPersistentActorAt(std::uint32_t index, std::uint32_t& key, std::uint32_t& handle);
    bool GetActorHealth(uintptr_t runtimeObject, std::uint32_t& current, std::uint32_t& maximum);
    // Native notifications, living actors only, equal maximums; no lethal or revival request.
    bool ApplyLivingActorHealth(std::uint32_t handle, uintptr_t expectedObject,
        std::uint32_t health, std::uint32_t maximum);
    bool ReadWorldClock(std::uint32_t& ticks);
    bool AlignWorldClock(std::uint32_t ticks);
    bool IsActiveObject(uintptr_t runtimeObject);
    bool IsActiveComponent(uintptr_t component);

    bool ReadBytes(uintptr_t address, void* destination, std::size_t size);

    template <typename T>
    bool Read(uintptr_t address, T& value)
    {
        value = {};
        return ReadBytes(address, &value, sizeof(T));
    }
}
