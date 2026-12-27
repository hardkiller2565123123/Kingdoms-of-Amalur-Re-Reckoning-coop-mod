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
    constexpr std::uint32_t ScaleLivingHealth(std::uint32_t health, std::uint32_t hostMaximum, std::uint32_t localMaximum)
    {
        if (!health || health > hostMaximum || !localMaximum) return 0;
        const auto scaled = (std::uint64_t(health) * localMaximum + hostMaximum / 2) / hostMaximum;
        return scaled ? static_cast<std::uint32_t>(scaled) : 1u;
    }
    // killer: actor credited with the kill (its experience, quest counters and
    // loot rules then run natively), or zero.
    bool ApplyActorDeath(std::uint32_t handle, uintptr_t expectedObject, std::uint32_t killer);
    // Experience the game itself assigns to this creature, or zero.
    std::uint32_t GetActorExperience(std::uint32_t handle, std::uint32_t player);
    // F508B0: 0 enemy, 1 neutral, 2 and 3 friendly; -1 without a faction.
    int GetActorRelation(uintptr_t runtimeObject, std::uint32_t otherHandle);
    // Factions decide who fights whom. Values are stable resource keys, sorted.
    constexpr unsigned kMaxFactions = 14;
    bool GetActorFactions(uintptr_t runtimeObject, std::uint32_t (&keys)[kMaxFactions], unsigned& count);
    bool SetActorFactions(std::uint32_t handle, uintptr_t expectedObject, const std::uint32_t* keys, unsigned count);
    // Milliseconds per regenerated health point; zero never regenerates.
    bool ExchangeActorRegeneration(uintptr_t runtimeObject, std::int32_t value, std::int32_t& previous);
    // Native health change (UI, reactions and death handled by the game).
    bool ModifyActorHealth(std::uint32_t handle, uintptr_t expectedObject, std::int32_t delta);
    bool ApplyLivingActorHealth(std::uint32_t handle, uintptr_t expectedObject,
        std::uint32_t health, std::uint32_t maximum);
    std::uint32_t GetRuntimeActorSlotCount();
    std::uint32_t GetRuntimeActorHandleAt(std::uint32_t index);
    // True from loading_screen_started (E5ED20) to loading_screen_finished
    // (E5ED50). The world already runs behind that screen, but creating actors
    // or changing it then can stall the engine's loader for good.
    bool IsLoadingScreenUp();
    bool ReadGatewayOpen(uintptr_t object, bool& open);
    bool SetGatewayOpen(std::uint32_t handle, uintptr_t object, bool open);
    bool ReadWorldClock(std::uint32_t& ticks);
    bool AlignWorldClock(std::uint32_t ticks);
    // Native create_actor: a portable type key placed in the reference actor's space.
    bool SpawnActor(std::uint32_t typeKey, const float (&position)[3], std::uint32_t referenceHandle, std::uint32_t& handle);
    // Native destroy_actor: queued for the engine's safe update phase. True when already gone.
    bool DestroyActor(std::uint32_t handle, uintptr_t expectedObject);
    bool IsActiveObject(uintptr_t runtimeObject);
    bool IsActiveComponent(uintptr_t component);

    bool ReadBytes(uintptr_t address, void* destination, std::size_t size);

    // The game reserves two loading screen handles and frees them late, on the
    // render thread. Travelling a few times in a row needed a third one and the
    // game wrote out of bounds. Moves the table to a larger one, once.
    // 0: not ready yet, 1: done, -1: this game build looks different.
    int GrowLoadingScreenPool();
    bool SetActorHidden(uintptr_t runtimeObject, bool hidden);

    template <typename T>
    bool Read(uintptr_t address, T& value)
    {
        value = {};
        return ReadBytes(address, &value, sizeof(T));
    }
}
