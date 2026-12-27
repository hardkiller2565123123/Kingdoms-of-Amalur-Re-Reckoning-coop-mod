#pragma once

#include "core/Vec3.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace RemotePlayerManager
{
    // Called by the native render-transform hook; zero preserves native input.
    uintptr_t PrepareRenderMatrix(uintptr_t rendering);
    struct ProxyDiagnostics
    {
        std::uint32_t PlayerId = 0;
        std::uint32_t GamePlayerIndex = 0;
        std::uint32_t ObjectHandle = 0;
        std::uint32_t PersistentActorHandle = 0;
        std::uint32_t DefinitionHandle = 0;
        std::uint32_t ActorStateHandle = 0;
        std::uint32_t SnapshotRevision = 0;

        uintptr_t PlayerContext = 0;
        uintptr_t RuntimeObject = 0;
        uintptr_t TransformComponent = 0;
        uintptr_t ActorStateComponent = 0;
        uintptr_t EquipmentComponent = 0;
        uintptr_t AppearanceComponent = 0;
        uintptr_t RigSwapComponent = 0;
        uintptr_t ActorStateEntry = 0;

        bool Connected = false;
        bool HasSnapshot = false;
        bool PlayerPostSetupApplied = false;
        bool PlayerContextFound = false;
        bool PlayerContextBound = false;
        bool PlayerContextActivated = false;
        bool AdditionalPlayerStateApplied = false;
        bool ComponentCloneApplied = false;
        bool ComponentFinalizeApplied = false;
        bool LateActorFinalizeApplied = false;
        bool AppearanceRefreshApplied = false;
        bool ActorStateResolved = false;
        unsigned int AppearanceRefreshPasses = 0;
        bool Manual = false;
        std::string SpawnStatus;
    };

    void Initialize();
    void Shutdown();
    void Update();
    void PumpGameThread();
    // Place the local character beside this player once both share an area.
    void RequestArrival(std::uint32_t playerId);


    std::size_t GetVisibleProxyCount();

    std::uint32_t GetProxyObjectHandle();
    uintptr_t GetProxyRuntimeObject();
    uintptr_t GetProxyTransformComponent();
    uintptr_t GetProxyActorStateComponent();
    uintptr_t GetProxyAppearanceComponent();

    std::uint32_t GetProxyObjectHandle(std::uint32_t playerId);
    uintptr_t GetProxyRuntimeObject(std::uint32_t playerId);
    uintptr_t GetProxyTransformComponent(std::uint32_t playerId);
    uintptr_t GetProxyActorStateComponent(std::uint32_t playerId);
    uintptr_t GetProxyAppearanceComponent(std::uint32_t playerId);
    std::uint32_t GetProxyActorStateHandle(std::uint32_t playerId);

    ProxyDiagnostics GetProxyDiagnostics(std::uint32_t playerId);

    std::vector<std::uint32_t> GetActiveProxyPlayerIds();
    bool RefreshProxyRuntimeState(std::uint32_t playerId);
    void SetVisualSyncResult(std::uint32_t playerId, std::uint32_t revision, bool applied);

#ifdef AMALUR_TEST_HOOKS
    void TestPlace(float x, float y, float z, bool body);
#endif

    std::string GetStatusText();
}
