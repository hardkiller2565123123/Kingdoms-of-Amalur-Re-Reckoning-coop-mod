#pragma once

#include <cstdint>
#include <string>
#include "network/NetworkProtocol.h"

namespace MotionReplication
{
    // Moves the local player and their physics body in the next movement update.
    void PlaceLocalPlayer(float x, float y, float z);
    // Actors whose position belongs to the mod; their physics body follows it.
    void SetFriendBodies(const std::uint32_t* handles, std::size_t count);

    struct Stats
    {
        bool HookInstalled = false;
        std::uint32_t LastHash = 0;
        std::uint32_t LastSequence = 0;
        std::uint64_t SentPackets = 0;
        std::uint64_t ReceivedPackets = 0;
        std::uint64_t DroppedPackets = 0;
        std::uint64_t ReplayCount = 0;

        int ControllerComponentIndex = -1;
        int LocalActorStateIndex = -1;
        int RemoteActorStateIndex = -1;

        uintptr_t LocalActorStateEntry = 0;
        uintptr_t RemoteActorStateEntry = 0;
        uintptr_t RemoteActorStateComponent = 0;
        std::uint32_t RemoteActorStateHandle = 0;

        uintptr_t LocalController = 0;
        uintptr_t LastRemoteController = 0;
        uintptr_t LocalControllerQueue = 0;
        uintptr_t RemoteControllerQueue = 0;

        std::uint32_t LocalControllerA8 = 0;
        std::uint32_t LocalControllerAC = 0;
        std::uint32_t LocalControllerB4 = 0;
        std::uint32_t RemoteControllerA8 = 0;
        std::uint32_t RemoteControllerAC = 0;
        std::uint32_t RemoteControllerB4 = 0;

        std::string Status;
    };

    void Initialize();
    void Shutdown();

    // Called from the render thread before Present. Engine replay is
    // kept off the UDP/update worker so motion requests enter through the same
    // thread as the verified render-thread actor operations.
    void PumpRemoteMotionOnGameThread();

    // A newly spawned proxy must resolve a fresh actor-state/controller graph.
    void InvalidateRemoteController(std::uint32_t actorNetId);

    // Clears cached controllers and queued motion while the game is unloading or
    // changing worlds. No engine calls are made from this reset.
    void ResetForWorldTransition();

    std::uint32_t WorldRigKey(uintptr_t object);
    bool HasWorldController(uintptr_t object);
    bool CaptureWorldActor(uintptr_t object, AmalurNet::WorldMotionState& state);
    bool ApplyWorldActor(uintptr_t object, std::uint32_t handle, std::uint32_t space,
        const AmalurNet::WorldMotionState& state, std::uint64_t receivedAt);
    void ClearWorldActors();
    void ReleaseWorldActor(std::uint32_t handle);

    Stats GetStats();
}
