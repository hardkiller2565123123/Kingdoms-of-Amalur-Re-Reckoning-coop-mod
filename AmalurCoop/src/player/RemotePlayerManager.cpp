#include "player/RemotePlayerManager.h"
#include "visual/MotionBuffer.h"

#include "engine/EngineRuntime.h"
#include "engine/NativeVisualCalls.h"
#include <cmath>
#include <cstring>
#include "core/Logger.h"
#include "visual/MotionReplication.h"
#include "network/NetworkManager.h"
#include "player/PlayerAppearanceRuntime.h"
#include "player/PlayerLifecycleSync.h"
#include "menu/SessionFeatures.h"
#include "player/PlayerProxySpawner.h"
#include "player/PositionTracker.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <atomic>
#include <algorithm>
#include <cstdint>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace
{
    constexpr uintptr_t kSetActorWorldPositionIda = 0x00F5DD50;
    constexpr std::uint64_t kRemoteTransformTimeoutMs = 3000;
    constexpr ULONGLONG kSpawnRetryMs = 5000;
    constexpr ULONGLONG kWorldStableDelayMs = 1200;
    constexpr unsigned int kFastSpawnAttempts = 3;
    constexpr ULONGLONG kSlowSpawnRetryMs = 30000;
    constexpr std::uint32_t kManualProxyPlayerId = 0xFFFFFFFEu;

    using SetActorWorldPositionFn = int(__thiscall*)(void*, const void*);

    struct EngineVec4
    {
        float X;
        float Y;
        float Z;
        float W;
    };

    struct Proxy
    {
        std::uint32_t PlayerId = 0;
        std::uint32_t GamePlayerIndex = 0;
        std::uint32_t ObjectHandle = 0;
        std::uint32_t PersistentActorHandle = 0;
        std::uint32_t DefinitionHandle = 0;
        std::uint32_t ActorStateHandle = 0;

        uintptr_t PlayerContext = 0;
        uintptr_t RuntimeObject = 0;
        uintptr_t TransformComponent = 0;
        uintptr_t ActorStateComponent = 0;
        uintptr_t EquipmentComponent = 0;
        uintptr_t AppearanceComponent = 0;
        uintptr_t RigSwapComponent = 0;
        uintptr_t ActorStateEntry = 0;

        NetworkManager::PlayerSnapshot Snapshot{};
        bool HasSnapshot = false;

        Vec3 Target{};
        Vec3 RenderPosition{};
        float RenderRotation[4]{ 0, 0, 0, 1 };
        MotionBuffer Motion;
        // Native transform value is 0x30 bytes (AC5560 copies its flag at +2C).
        // Publish a value, not a live C6 pointer, to render callbacks.
        alignas(16) unsigned char PublishedMatrix[0x30]{};
        ULONGLONG MatrixPublishedAt = 0;
        bool HasRenderRotation = false;
        std::uint64_t LastSeenMs = 0;
        ULONGLONG LastSpawnAttempt = 0;
        ULONGLONG LastAppearanceRefresh = 0;
        ULONGLONG LastRuntimeCheck = 0;
        ULONGLONG MissingRuntimeSince = 0;
        ULONGLONG LastUsable = 0;
        unsigned int SpawnAttempts = 0;
        unsigned int AppearanceRefreshPasses = 0;

        bool SpawnQueued = false;
        bool Connected = false;
        bool Manual = false;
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
        std::string SpawnStatus;
    };

    std::mutex g_mutex;
    std::map<std::uint32_t, Proxy> g_proxies;
    std::vector<std::uint32_t> g_spawnQueue;
    // A proxy is created from the local player's persistent actor. Destroying
    // it makes the engine hide and stop animating the LOCAL player as well, so
    // proxies are never destroyed: they wait out of sight and are reused.
    void WriteHealth(uintptr_t component, std::uint32_t value)
    {
        __try
        {
            *reinterpret_cast<std::uint32_t*>(component + 0x4C) = value;
            *reinterpret_cast<std::uint32_t*>(component + 0x48) = value;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    struct ParkedProxy { Proxy Value; ULONGLONG NextMove = 0; };
    std::vector<ParkedProxy> g_parked;
    constexpr ULONGLONG kUnavailableGraceMs = 3000;
    constexpr float kParkedDepth = 20000.0f;
    std::atomic<bool> g_spawnInProgress{ false };
    std::atomic<bool> g_worldReady{ false };
    uintptr_t g_worldLocalRuntime = 0;
    std::uint32_t g_worldLocalHandle = 0;
    ULONGLONG g_worldStableSince = 0;
    std::uint32_t g_arrivedJoin = 0; // render thread; once per explicit Join
    std::atomic<std::uint32_t> g_arriveAt{ 0 };
    std::atomic<ULONGLONG> g_arriveUntil{ 0 };
    std::string g_status = "Waiting for remote players";

    bool CallSetWorldPosition(uintptr_t transform, const EngineVec4& position)
    {
        const auto setPosition = reinterpret_cast<SetActorWorldPositionFn>(
            EngineRuntime::RuntimeAddress(kSetActorWorldPositionIda));
        if (!setPosition || !transform)
            return false;

        __try
        {
            setPosition(reinterpret_cast<void*>(transform), &position);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool PlaceLocalPlayer(uintptr_t transform, const EngineVec4& position)
    {
        if (!CallSetWorldPosition(transform, position)) return false;
        MotionReplication::PlaceLocalPlayer(position.X, position.Y, position.Z);
        return true;
    }

    bool ApplyRotation(uintptr_t transform, const float* rotation)
    {
        if (!EngineRuntime::IsActiveComponent(transform)) return false;
        __try
        {
            // PartLocation +34 is the quaternion used by F4F6A0 and F3BCF0.
            // Recompute its derived matrix/basis and dirty PartRendering.
            for (unsigned i = 0; i < 4; ++i)
                *reinterpret_cast<float*>(transform + 0x34 + i * 4) = rotation[i];
            using Rebuild = void(__thiscall*)(void*);
            reinterpret_cast<Rebuild>(EngineRuntime::RuntimeAddress(0x00F3BCF0))(
                reinterpret_cast<void*>(transform));
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    void RefreshRenderTransform(uintptr_t rendering)
    {
        if (!EngineRuntime::IsActiveComponent(rendering)) return;
        __try
        {
            // Publish the corrected C6 transform into the render tree now,
            // including frames when the ordinary component scheduler is paused.
            NativeVisualCalls::UpdateWorldTransform(EngineRuntime::RuntimeAddress(0x00F3DBD0),
                reinterpret_cast<void*>(rendering));
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    void ClearProxyRuntime(Proxy& proxy)
    {
        proxy.Motion.Clear();
        proxy.MatrixPublishedAt = 0;
        proxy.HasRenderRotation = false;
        proxy.LastRuntimeCheck = 0;
        proxy.MissingRuntimeSince = 0;
        proxy.ObjectHandle = 0;
        proxy.PersistentActorHandle = 0;
        proxy.DefinitionHandle = 0;
        proxy.ActorStateHandle = 0;
        proxy.PlayerContext = 0;
        proxy.RuntimeObject = 0;
        proxy.TransformComponent = 0;
        proxy.ActorStateComponent = 0;
        proxy.EquipmentComponent = 0;
        proxy.AppearanceComponent = 0;
        proxy.RigSwapComponent = 0;
        proxy.ActorStateEntry = 0;
        proxy.PlayerPostSetupApplied = false;
        proxy.PlayerContextFound = false;
        proxy.PlayerContextBound = false;
        proxy.PlayerContextActivated = false;
        proxy.AdditionalPlayerStateApplied = false;
        proxy.ComponentCloneApplied = false;
        proxy.ComponentFinalizeApplied = false;
        proxy.LateActorFinalizeApplied = false;
        proxy.AppearanceRefreshApplied = false;
        proxy.ActorStateResolved = false;
        proxy.LastAppearanceRefresh = 0;
        proxy.AppearanceRefreshPasses = 0;
        proxy.SpawnQueued = false;
    }

    void ParkProxyLocked(const Proxy& proxy)
    {
        if (!proxy.ObjectHandle || !proxy.RuntimeObject || proxy.ObjectHandle == PositionTracker::GetObjectHandle()) return;
        for (const auto& parked : g_parked) if (parked.Value.ObjectHandle == proxy.ObjectHandle) return;
        g_parked.push_back({ proxy, 0 });
    }

    bool ParkedAlive(const ParkedProxy& parked)
    {
        return parked.Value.ObjectHandle != PositionTracker::GetObjectHandle() &&
            EngineRuntime::ResolveActorHandle(parked.Value.ObjectHandle) == parked.Value.RuntimeObject &&
            EngineRuntime::IsActiveObject(parked.Value.RuntimeObject);
    }

    bool AdoptParkedLocked(Proxy& proxy)
    {
        while (!g_parked.empty())
        {
            const auto parked = std::move(g_parked.back());
            g_parked.pop_back();
            // Actors that went away with an unloaded area simply drop out here.
            if (!ParkedAlive(parked)) continue;
            auto adopted = parked.Value;
            adopted.PlayerId = proxy.PlayerId;
            adopted.GamePlayerIndex = proxy.GamePlayerIndex;
            adopted.Snapshot = proxy.Snapshot; adopted.HasSnapshot = proxy.HasSnapshot;
            adopted.Target = proxy.Target; adopted.LastSeenMs = proxy.LastSeenMs;
            adopted.LastUsable = proxy.LastUsable;
            adopted.Connected = true; adopted.Manual = proxy.Manual; adopted.SpawnQueued = false;
            adopted.Motion.Clear(); adopted.MatrixPublishedAt = 0; adopted.HasRenderRotation = false;
            adopted.LastRuntimeCheck = 0; adopted.MissingRuntimeSince = 0;
            adopted.TransformComponent = EngineRuntime::GetComponent(adopted.RuntimeObject, 6, true);
            adopted.SpawnStatus = "Reused waiting proxy";
            proxy = adopted;
            return true;
        }
        return false;
    }

    void ResetProxyForWorldTransition(Proxy& proxy)
    {
        ParkProxyLocked(proxy);
        ClearProxyRuntime(proxy);
        proxy.SpawnAttempts = 0;
        proxy.LastSpawnAttempt = 0;
        proxy.SpawnStatus = "Waiting for the local world to finish loading";
    }

    struct LocalWorldIdentity
    {
        bool Valid = false;
        std::uint32_t Handle = 0;
        uintptr_t Runtime = 0;
        uintptr_t Transform = 0;
    };

    LocalWorldIdentity CaptureLocalWorldIdentity()
    {
        LocalWorldIdentity identity{};
        if (!PositionTracker::HasPosition() || PositionTracker::GetConfidence() != 100)
            return identity;

        identity.Handle = PositionTracker::GetObjectHandle();
        identity.Runtime = PositionTracker::GetRuntimeObject();
        identity.Transform = PositionTracker::GetTransformComponent();
        if (!identity.Handle || !identity.Runtime || !identity.Transform)
            return identity;

        if (EngineRuntime::ResolveActorHandle(identity.Handle) != identity.Runtime ||
            !EngineRuntime::IsActiveObject(identity.Runtime) ||
            EngineRuntime::GetComponent(identity.Runtime, 6, true) != identity.Transform)
        {
            identity = {};
            return identity;
        }

        identity.Valid = true;
        return identity;
    }

    bool UpdateWorldGate()
    {
        const LocalWorldIdentity local = CaptureLocalWorldIdentity();
        const ULONGLONG now = GetTickCount64();
        std::vector<std::uint32_t> invalidatedPlayers;
        bool resetMotion = false;
        bool transitionDetected = false;
        bool becameReady = false;
        bool ready = false;

        {
            std::lock_guard<std::mutex> lock(g_mutex);

            if (!local.Valid)
            {
                if (g_worldReady.load(std::memory_order_relaxed) ||
                    g_worldLocalRuntime || g_worldLocalHandle)
                {
                    for (auto& pair : g_proxies)
                    {
                        if (pair.second.ObjectHandle || pair.second.RuntimeObject)
                            invalidatedPlayers.push_back(pair.first);
                        ResetProxyForWorldTransition(pair.second);
                    }
                    g_spawnQueue.clear();
                    resetMotion = true;
                    transitionDetected = true;
                }

                g_worldLocalRuntime = 0;
                g_worldLocalHandle = 0;
                g_worldStableSince = 0;
                g_worldReady.store(false, std::memory_order_release);
                g_status = "Waiting for local world/runtime";
            }
            else if (local.Runtime != g_worldLocalRuntime || local.Handle != g_worldLocalHandle)
            {
                for (auto& pair : g_proxies)
                {
                    if (pair.second.ObjectHandle || pair.second.RuntimeObject)
                        invalidatedPlayers.push_back(pair.first);
                    ResetProxyForWorldTransition(pair.second);
                }
                g_spawnQueue.clear();

                g_worldLocalRuntime = local.Runtime;
                g_worldLocalHandle = local.Handle;
                g_worldStableSince = now;
                g_worldReady.store(false, std::memory_order_release);
                g_status = "Local world changed; waiting for runtime to stabilize";
                resetMotion = true;
                transitionDetected = true;
            }
            else
            {
                ready = g_worldReady.load(std::memory_order_relaxed);
                if (!ready && EngineRuntime::IsLoadingScreenUp())
                {
                    g_worldStableSince = now;
                    g_status = "Waiting for the loading screen to finish";
                }
                if (!ready && g_worldStableSince && now - g_worldStableSince >= kWorldStableDelayMs)
                {
                    g_worldReady.store(true, std::memory_order_release);
                    ready = true;
                    becameReady = true;
                    g_status = "Local world stable; remote proxies may spawn";
                }
            }
        }

        if (resetMotion)
            MotionReplication::ResetForWorldTransition();

        if (transitionDetected)
        {
            Logger::Write(
                Logger::Level::Info,
                "World transition detected; remote runtime/controller references suspended");
        }
        if (becameReady)
        {
            Logger::Write(
                Logger::Level::Success,
                "Local world stable; remote player spawning/motion resumed");
        }

        for (const std::uint32_t playerId : invalidatedPlayers)
        {
            MotionReplication::InvalidateRemoteController(playerId);
            PlayerLifecycleSync::NotifyProxyRemoved(playerId);
        }

        return ready || g_worldReady.load(std::memory_order_acquire);
    }

    std::uint32_t AssignGamePlayerIndexLocked(std::uint32_t playerId)
    {
        auto existing = g_proxies.find(playerId);
        if (existing != g_proxies.end() && existing->second.GamePlayerIndex)
            return existing->second.GamePlayerIndex;

        auto inUse = [](std::uint32_t index)
        {
            for (const auto& pair : g_proxies)
            {
                if (pair.second.GamePlayerIndex == index)
                    return true;
            }
            return false;
        };

        // These are logical network/player slots only. Do not commandeer a
        // Player_Manager context owned by the game; those contexts participate
        // in level-load lifecycle and can destroy/rebind our proxy.
        for (std::uint32_t index = 1; index < 16; ++index)
        {
            if (!inUse(index))
                return index;
        }
        return 0;
    }

    bool SpawnProxy(std::uint32_t playerId)
    {
        PlayerProxySpawner::SpawnOptions options{};
        bool manual = false, reused = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            auto it = g_proxies.find(playerId);
            if (it == g_proxies.end())
                return false;

            auto& proxy = it->second;
            if (!proxy.Connected || proxy.ObjectHandle || proxy.TransformComponent)
            {
                proxy.SpawnQueued = false;
                return false;
            }
            manual = proxy.Manual;
            if (!manual && !proxy.GamePlayerIndex)
                proxy.GamePlayerIndex = AssignGamePlayerIndexLocked(playerId);

            reused = AdoptParkedLocked(proxy);
            options.GamePlayerIndex = proxy.GamePlayerIndex;
            options.TryBindPlayerContext = false;
            if (proxy.HasSnapshot)
            {
                // Runtime definition/setup handles belong to the sender's
                // process. Create a local player actor, then apply asset-keyed
                // peer visuals. Never interpret a foreign registry index here.
                options.PreferredDefinitionHandle = 0;
                options.PlayerSetupValue = 0;
            }
        }

        if (reused)
        {
            MotionReplication::InvalidateRemoteController(playerId);
            PlayerLifecycleSync::NotifyProxySpawn(playerId);
            Logger::WriteFormat(Logger::Level::Success, "Remote player %u reuses a waiting proxy (handle=%08X)", playerId, RemotePlayerManager::GetProxyObjectHandle(playerId));
            return true;
        }

        const PlayerProxySpawner::SpawnResult spawned =
            PlayerProxySpawner::SpawnFromLocalPlayer(options);
        if (!spawned.Success)
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            auto it = g_proxies.find(playerId);
            if (it != g_proxies.end())
            {
                it->second.SpawnQueued = false;
                // A failed post-spawn check may still have allocated an actor.
                // Retain its identity so recovery never allocates a duplicate.
                if (spawned.ObjectHandle != PositionTracker::GetObjectHandle())
                    it->second.ObjectHandle = spawned.ObjectHandle;
                it->second.SpawnStatus = spawned.Status;
            }
            g_status = "Player-style proxy spawn failed: " + spawned.Status;
            Logger::WriteFormat(
                Logger::Level::Error,
                "Remote player %u spawn failed: %s",
                playerId,
                spawned.Status.c_str());
            return false;
        }

        {
            std::lock_guard<std::mutex> lock(g_mutex);
            auto& proxy = g_proxies[playerId];
            proxy.PlayerId = playerId;
            proxy.GamePlayerIndex = spawned.GamePlayerIndex;
            proxy.ObjectHandle = spawned.ObjectHandle;
            proxy.PersistentActorHandle = spawned.PersistentActorHandle;
            proxy.DefinitionHandle = spawned.DefinitionHandle;
            proxy.ActorStateHandle = spawned.ActorStateHandle;
            proxy.PlayerContext = spawned.PlayerContext;
            proxy.RuntimeObject = spawned.RuntimeObject;
            proxy.TransformComponent = spawned.TransformComponent;
            proxy.ActorStateComponent = spawned.ActorStateComponent;
            proxy.EquipmentComponent = spawned.EquipmentComponent;
            proxy.AppearanceComponent = spawned.AppearanceComponent;
            proxy.RigSwapComponent = spawned.RigSwapComponent;
            proxy.ActorStateEntry = spawned.ActorStateEntry;
            proxy.PlayerPostSetupApplied = spawned.PlayerPostSetupApplied;
            proxy.PlayerContextFound = spawned.PlayerContextFound;
            proxy.PlayerContextBound = spawned.PlayerContextBound;
            proxy.PlayerContextActivated = spawned.PlayerContextActivated;
            proxy.AdditionalPlayerStateApplied = spawned.AdditionalPlayerStateApplied;
            proxy.ComponentCloneApplied = spawned.ComponentCloneApplied;
            proxy.ComponentFinalizeApplied = spawned.ComponentFinalizeApplied;
            proxy.LateActorFinalizeApplied = spawned.LateActorFinalizeApplied;
            proxy.AppearanceRefreshApplied = spawned.AppearanceRefreshApplied;
            proxy.ActorStateResolved = spawned.ActorStateResolved;
            proxy.LastAppearanceRefresh = GetTickCount64();
            proxy.AppearanceRefreshPasses = 1u;
            proxy.SpawnStatus = spawned.Status;
            proxy.SpawnQueued = false;

            g_status = "Player-style remote proxy active: " + spawned.Status;
        }

        MotionReplication::InvalidateRemoteController(playerId);
        PlayerLifecycleSync::NotifyProxySpawn(playerId);

        Logger::WriteFormat(
            Logger::Level::Success,
            "Remote player %u proxy active: gameSlot=%u handle=0x%08X object=0x%08X transform=0x%08X stateComp=0x%08X equipment=0x%08X appearance=0x%08X rigSwap=0x%08X visualImport=%s visualActivate=%s nativeFinalize=%s visualRebuild=%s playerCtx=0x%08X bound=%s",
            playerId,
            spawned.GamePlayerIndex,
            spawned.ObjectHandle,
            static_cast<unsigned int>(spawned.RuntimeObject),
            static_cast<unsigned int>(spawned.TransformComponent),
            static_cast<unsigned int>(spawned.ActorStateComponent),
            static_cast<unsigned int>(spawned.EquipmentComponent),
            static_cast<unsigned int>(spawned.AppearanceComponent),
            static_cast<unsigned int>(spawned.RigSwapComponent),
            spawned.ComponentCloneApplied ? "yes" : "no",
            spawned.ComponentFinalizeApplied ? "yes" : "no",
            spawned.LateActorFinalizeApplied ? "yes" : "no",
            spawned.AppearanceRefreshApplied ? "yes" : "no",
            static_cast<unsigned int>(spawned.PlayerContext),
            spawned.PlayerContextBound ? "yes" : "no");
        return true;
    }

    bool MoveProxy(std::uint32_t playerId, uintptr_t transform, const Vec3& target)
    {
        const EngineVec4 position{ target.X, target.Y, target.Z, 1.0f };
        if (CallSetWorldPosition(transform, position))
            return true;

        {
            std::lock_guard<std::mutex> lock(g_mutex);
            auto it = g_proxies.find(playerId);
            if (it != g_proxies.end())
            {
                // A transform call failing does not prove the actor was destroyed.
                // Keep its handle and let the registry recovery pass rebind it.
                it->second.TransformComponent = 0;
                it->second.LastRuntimeCheck = 0;
                it->second.SpawnStatus = "Transform unavailable; checking existing actor";
            }
        }

        MotionReplication::InvalidateRemoteController(playerId);
        Logger::WriteFormat(
            Logger::Level::Error,
            "Remote player %u transform update failed; actor recovery scheduled",
            playerId);
        return false;
    }

    std::uint32_t FirstProxyIdLocked()
    {
        for (const auto& pair : g_proxies)
        {
            if (pair.second.TransformComponent)
                return pair.first;
        }
        return 0;
    }

    RemotePlayerManager::ProxyDiagnostics BuildDiagnostics(const Proxy& proxy)
    {
        RemotePlayerManager::ProxyDiagnostics diagnostics{};
        diagnostics.PlayerId = proxy.PlayerId;
        diagnostics.GamePlayerIndex = proxy.GamePlayerIndex;
        diagnostics.ObjectHandle = proxy.ObjectHandle;
        diagnostics.PersistentActorHandle = proxy.PersistentActorHandle;
        diagnostics.DefinitionHandle = proxy.DefinitionHandle;
        diagnostics.ActorStateHandle = proxy.ActorStateHandle;
        diagnostics.SnapshotRevision = proxy.Snapshot.Revision;
        diagnostics.PlayerContext = proxy.PlayerContext;
        diagnostics.RuntimeObject = proxy.RuntimeObject;
        diagnostics.TransformComponent = proxy.TransformComponent;
        diagnostics.ActorStateComponent = proxy.ActorStateComponent;
        diagnostics.EquipmentComponent = proxy.EquipmentComponent;
        diagnostics.AppearanceComponent = proxy.AppearanceComponent;
        diagnostics.RigSwapComponent = proxy.RigSwapComponent;
        diagnostics.ActorStateEntry = proxy.ActorStateEntry;
        diagnostics.Connected = proxy.Connected;
        diagnostics.HasSnapshot = proxy.HasSnapshot;
        diagnostics.PlayerPostSetupApplied = proxy.PlayerPostSetupApplied;
        diagnostics.PlayerContextFound = proxy.PlayerContextFound;
        diagnostics.PlayerContextBound = proxy.PlayerContextBound;
        diagnostics.PlayerContextActivated = proxy.PlayerContextActivated;
        diagnostics.AdditionalPlayerStateApplied = proxy.AdditionalPlayerStateApplied;
        diagnostics.ComponentCloneApplied = proxy.ComponentCloneApplied;
        diagnostics.ComponentFinalizeApplied = proxy.ComponentFinalizeApplied;
        diagnostics.LateActorFinalizeApplied = proxy.LateActorFinalizeApplied;
        diagnostics.AppearanceRefreshApplied = proxy.AppearanceRefreshApplied;
        diagnostics.ActorStateResolved = proxy.ActorStateResolved;
        diagnostics.AppearanceRefreshPasses = proxy.AppearanceRefreshPasses;
        diagnostics.Manual = proxy.Manual;
        diagnostics.SpawnStatus = proxy.SpawnStatus;
        return diagnostics;
    }
}

namespace RemotePlayerManager
{
    uintptr_t PrepareRenderMatrix(uintptr_t rendering)
    {
        if (!g_worldReady.load(std::memory_order_acquire)) return 0;
        alignas(16) thread_local unsigned char matrix[0x30];
        uintptr_t runtime = 0, transform = 0;
        std::uint32_t handle = 0;
        {
            // No native calls while holding this lock. Publication only copies
            // a small value; rendering never changes C6 or calls setters.
            std::lock_guard<std::mutex> lock(g_mutex);
            for (const auto& pair : g_proxies)
            {
                const auto& proxy = pair.second;
                if (!proxy.Connected || !proxy.MatrixPublishedAt || proxy.AppearanceComponent != rendering ||
                    GetTickCount64() - proxy.MatrixPublishedAt > kRemoteTransformTimeoutMs) continue;
                runtime = proxy.RuntimeObject; transform = proxy.TransformComponent;
                handle = proxy.ObjectHandle;
                std::memcpy(matrix, proxy.PublishedMatrix, sizeof(matrix));
                break;
            }
        }
        if (!handle || !transform || handle == PositionTracker::GetObjectHandle() ||
            EngineRuntime::ResolveActorHandle(handle) != runtime ||
            EngineRuntime::GetComponent(runtime, 6, true) != transform ||
            EngineRuntime::GetComponent(runtime, 7, true) != rendering) return 0;
        return reinterpret_cast<uintptr_t>(matrix);
    }

    void SetVisualSyncResult(std::uint32_t playerId, std::uint32_t revision, bool applied)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto it = g_proxies.find(playerId);
        if (it == g_proxies.end()) return;
        it->second.AppearanceRefreshApplied = applied;
        it->second.SpawnStatus = applied ? "Peer visual revision " + std::to_string(revision) + " applied" :
            "Peer visual apply failed; inspect asset/build diagnostics";
    }
    void RequestArrival(std::uint32_t playerId)
    {
        g_arriveUntil.store(GetTickCount64() + 180000); g_arriveAt.store(playerId);
    }
    void Initialize()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_proxies.clear();
        g_parked.clear();
        g_spawnQueue.clear();
        g_worldReady.store(false, std::memory_order_release);
        g_worldLocalRuntime = 0;
        g_worldLocalHandle = 0;
        g_worldStableSince = 0;
        g_status = "Waiting for local world/runtime";
        Logger::Write(
            Logger::Level::Success,
            "RemotePlayerManager initialized with player-style FC6170 proxy spawning");
    }

    void Shutdown()
    {
        Logger::Write("RemotePlayerManager shutdown");
    }

    // The host simulates every enemy, so enemy hits on another player land on
    // that player's proxy here. The proxy's own health is only a sensor: it is
    // kept at a large constant (it must never die, see g_parked) and every drop
    // is sent to its owner, whose game applies it to the real character.
    void PumpPlayerDamage()
    {
        constexpr std::uint32_t kSensor = 1000000;
        const auto mode = NetworkManager::GetMode();
        std::vector<std::pair<std::uint32_t, uintptr_t>> bodies;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            for (const auto& entry : g_proxies)
                if (entry.second.Connected && entry.second.RuntimeObject &&
                    EngineRuntime::ResolveActorHandle(entry.second.ObjectHandle) == entry.second.RuntimeObject)
                    bodies.push_back({ entry.first, entry.second.RuntimeObject });
        }
        const auto localHandle = PositionTracker::GetObjectHandle();
        const auto localObject = PositionTracker::GetRuntimeObject();
        for (const auto& body : bodies)
        {
            const auto health = EngineRuntime::GetComponent(body.second, 1, true);
            std::uint32_t current = 0, maximum = 0;
            if (!health || body.second == localObject || health == EngineRuntime::GetComponent(localObject, 1, true) ||
                !EngineRuntime::Read(health + 0x48, current) || !EngineRuntime::Read(health + 0x4C, maximum)) continue;
            // A stat refresh rewrites the maximum; that is not a hit.
            // PartFaction +58 is the last actor that struck this one. Creatures
            // hit friends' characters on every screen; only the local player's
            // own blows are PvP.
            std::uint32_t striker = 0;
            const auto faction = EngineRuntime::GetComponent(body.second, 8, true);
            if (maximum == kSensor && current < kSensor && NetworkManager::GetPvP() &&
                faction && EngineRuntime::Read(faction + 0x58, striker) && striker == localHandle)
                NetworkManager::ReportStrike(body.first, kSensor - current);
            else if (maximum == kSensor && current < kSensor && mode == NetworkManager::Mode::Host)
            {
                NetworkManager::AddPlayerDamage(body.first, kSensor - current);
                Logger::WriteFormat(Logger::Level::Debug, "Player %u hit for %u", body.first, kSensor - current);
            }
            if (maximum != kSensor || current != kSensor)
            {
                WriteHealth(health, kSensor);
            }
        }
        if (const auto damage = NetworkManager::TakePlayerDamage())
        {
            std::uint32_t health = 0, maximum = 0;
            const bool applied = EngineRuntime::GetActorHealth(localObject, health, maximum) && health &&
                EngineRuntime::ModifyActorHealth(localHandle, localObject,
                -static_cast<std::int32_t>((std::min)(damage, 0x7FFFFFFFu)));
            Logger::WriteFormat(Logger::Level::Debug, "Host reported %u damage to the local player applied=%d", damage, applied);
        }
        std::uint32_t attacker = 0;
        if (const auto damage = NetworkManager::TakeStrikes(attacker))
        {
            std::uint32_t health = 0, maximum = 0;
            if (!SessionFeatures::IsProtected() && EngineRuntime::GetActorHealth(localObject, health, maximum) && health &&
                EngineRuntime::ModifyActorHealth(localHandle, localObject, -static_cast<std::int32_t>(damage)))
            {
                std::uint32_t after = 0;
                const bool lethal = !EngineRuntime::GetActorHealth(localObject, after, maximum) || !after;
                SessionFeatures::OnLocalStrike(attacker, lethal);
                Logger::WriteFormat(Logger::Level::Debug, "Player %u hit the local player for %u (%u -> %u)", attacker, damage, health, after);
            }
        }
    }

    void PumpGameThread()
    {
        // Never touch remote actor/controller pointers while the game is
        // unloading or rebuilding the local world.
        if (!UpdateWorldGate())
            return;

        if (g_spawnInProgress.exchange(true, std::memory_order_acq_rel))
            return;

        std::uint32_t playerId = 0;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (!g_spawnQueue.empty())
            {
                playerId = g_spawnQueue.front();
                g_spawnQueue.erase(g_spawnQueue.begin());
            }
        }

        if (playerId)
            SpawnProxy(playerId);

        g_spawnInProgress.store(false, std::memory_order_release);
        PlayerLifecycleSync::PumpGameThread();
        PumpPlayerDamage();
        // Replay against the final controller, after spawning/appearance loads.
        MotionReplication::PumpRemoteMotionOnGameThread();
    }

    void Update()
    {
        const auto peers = NetworkManager::GetPeers();
        const ULONGLONG now = GetTickCount64();
        const bool worldReady = UpdateWorldGate();
        const auto localSpace = worldReady ? EngineRuntime::GetActorSpaceKey(PositionTracker::GetObjectHandle()) : 0;
        const auto join = NetworkManager::GetJoinGeneration();
        if (worldReady && join && join != g_arrivedJoin && NetworkManager::GetMode() == NetworkManager::Mode::Client)
        {
            for (const auto& host : peers)
            {
                if (host.PlayerId != 1 || !host.Connected || !host.HasTransform ||
                    !host.HasSnapshot || !localSpace || host.Snapshot.SpaceKey != localSpace ||
                    !host.Snapshot.DefinitionHandle ||
                    !host.LastTransformMs || now - host.LastTransformMs > kRemoteTransformTimeoutMs) continue;
                const auto transform = PositionTracker::GetTransformComponent();
                const EngineVec4 arrival{ host.Position.X + 100.0f, host.Position.Y, host.Position.Z, 1.0f };
                if (EngineRuntime::IsActiveComponent(transform) &&
                    std::isfinite(arrival.X) && std::isfinite(arrival.Y) && std::isfinite(arrival.Z) &&
                    PlaceLocalPlayer(transform, arrival))
                {
                    if (host.HasRotation) ApplyRotation(transform, host.Rotation);
                    g_arrivedJoin = join;
                    Logger::Write("Joined character positioned beside host after local world became ready");
                }
                break;
            }
        }
        if (const auto target = g_arriveAt.load(); target && worldReady)
        {
            // The game finishes its own placement up to a second after the new
            // area is ready, so keep placing until the character stays put.
            static ULONGLONG settledSince = 0, nextPlacement = 0;
            if (now > g_arriveUntil.load()) { g_arriveAt.store(0); settledSince = 0; }
            for (const auto& peer : peers)
            {
                if (peer.PlayerId != target || !peer.Connected || !peer.HasSnapshot || !peer.HasTransform || !localSpace ||
                    peer.Snapshot.SpaceKey != localSpace || now - peer.LastTransformMs > kRemoteTransformTimeoutMs) continue;
                const auto here = PositionTracker::GetPosition();
                const float dx = here.X - peer.Position.X, dy = here.Y - peer.Position.Y;
                if (dx * dx + dy * dy < 300.0f * 300.0f)
                {
                    if (!settledSince) settledSince = now;
                    if (now - settledSince > 1500)
                    {
                        g_arriveAt.store(0); settledSince = 0;
                        Logger::WriteFormat(Logger::Level::Info, "Arrived beside player %u", target);
                    }
                    break;
                }
                settledSince = 0;
                if (now < nextPlacement) break;
                nextPlacement = now + 250;
                const auto transform = PositionTracker::GetTransformComponent();
                // Their own spot is always walkable; beside it may be a wall.
                const EngineVec4 arrival{ peer.Position.X, peer.Position.Y, peer.Position.Z, 1.0f };
                if (EngineRuntime::IsActiveComponent(transform)) PlaceLocalPlayer(transform, arrival);
                break;
            }
        }
        std::set<std::uint32_t> activeIds;

        struct Move
        {
            std::uint32_t PlayerId;
            uintptr_t Transform;
            Vec3 Target;
            float Rotation[4]{ 0, 0, 0, 1 };
            bool HasRotation = false;
        };
        std::vector<Move> moves;
        std::vector<std::uint32_t> recoveredPlayers;

        {
            std::lock_guard<std::mutex> lock(g_mutex);

            for (const auto& peer : peers)
            {
                if (!peer.PlayerId || !peer.Connected ||
                    !peer.HasSnapshot || !localSpace || peer.Snapshot.SpaceKey != localSpace ||
                    !peer.Snapshot.DefinitionHandle ||
                    !peer.HasTransform)
                {
                    // One missed sample (a stutter, a menu) is not a departure.
                    const auto known = g_proxies.find(peer.PlayerId);
                    if (known != g_proxies.end() && known->second.Connected && peer.Connected &&
                        now - known->second.LastUsable < kUnavailableGraceMs &&
                        (!localSpace || !peer.Snapshot.SpaceKey || peer.Snapshot.SpaceKey == localSpace))
                        activeIds.insert(peer.PlayerId);
                    continue;
                }

                activeIds.insert(peer.PlayerId);
                auto& proxy = g_proxies[peer.PlayerId];
                proxy.PlayerId = peer.PlayerId;
                proxy.Connected = true;
                proxy.LastUsable = now;
                proxy.Manual = false;
                proxy.LastSeenMs = peer.LastSeenMs;
                proxy.HasSnapshot = peer.HasSnapshot;
                if (peer.HasSnapshot)
                    proxy.Snapshot = peer.Snapshot;
                if (!proxy.GamePlayerIndex)
                    proxy.GamePlayerIndex = AssignGamePlayerIndexLocked(peer.PlayerId);
                if (peer.HasTransform)
                {
                    proxy.Target = { peer.Position.X, peer.Position.Y, peer.Position.Z };
                    MotionBuffer::Pose pose{ { peer.Position.X, peer.Position.Y, peer.Position.Z } };
                    pose.HasRotation = peer.HasRotation;
                    std::memcpy(pose.Rotation, peer.Rotation, sizeof(pose.Rotation));
                    proxy.Motion.Push(peer.CapturedUs, peer.ArrivedUs, pose);
                }
                else proxy.Motion.Clear();

                // Validate cached identity at 1 Hz, including actors whose initial
                // spawn returned before their components became available.
                if (worldReady && proxy.ObjectHandle && now - proxy.LastRuntimeCheck >= 1000)
                {
                    proxy.LastRuntimeCheck = now;
                    const auto runtime = EngineRuntime::ResolveActorHandle(proxy.ObjectHandle);
                    if (!runtime)
                    {
                        if (!proxy.MissingRuntimeSince) proxy.MissingRuntimeSince = now;
                        if (now - proxy.MissingRuntimeSince >= kSpawnRetryMs)
                        {
                            ClearProxyRuntime(proxy);
                            proxy.SpawnAttempts = 0;
                            proxy.LastSpawnAttempt = now;
                            proxy.SpawnStatus = "Actor removed; replacement scheduled";
                            recoveredPlayers.push_back(peer.PlayerId);
                        }
                    }
                    else
                    {
                        proxy.MissingRuntimeSince = 0;
                        const auto transform = EngineRuntime::IsActiveObject(runtime)
                            ? EngineRuntime::GetComponent(runtime, 6, true) : 0;
                        const auto rendering = EngineRuntime::GetComponent(runtime, 7, true);
                        if (proxy.RuntimeObject != runtime || proxy.TransformComponent != transform ||
                            proxy.AppearanceComponent != rendering)
                        {
                            proxy.RuntimeObject = runtime;
                            proxy.TransformComponent = transform;
                            proxy.ActorStateComponent = rendering;
                            proxy.AppearanceComponent = rendering;
                            proxy.EquipmentComponent = EngineRuntime::GetComponent(runtime, 9, true);
                            proxy.RigSwapComponent = EngineRuntime::GetComponent(runtime, 42, false);
                            proxy.ActorStateHandle = 0;
                            if (rendering) EngineRuntime::Read(rendering + 0x9C, proxy.ActorStateHandle);
                            proxy.ActorStateResolved = proxy.ActorStateHandle >= 2;
                            proxy.SpawnStatus = transform ? "Existing actor recovered" : "Waiting for actor activation";
                            recoveredPlayers.push_back(peer.PlayerId);
                        }
                    }
                }

                const bool freshTransform = peer.HasTransform &&
                    now - peer.LastTransformMs <= kRemoteTransformTimeoutMs;
                if (worldReady && freshTransform && !proxy.ObjectHandle && !proxy.TransformComponent && !proxy.SpawnQueued &&
                    now - proxy.LastSpawnAttempt >= (proxy.SpawnAttempts < kFastSpawnAttempts ? kSpawnRetryMs : kSlowSpawnRetryMs))
                {
                    proxy.LastSpawnAttempt = now;
                    ++proxy.SpawnAttempts;
                    proxy.SpawnQueued = true;
                    proxy.SpawnStatus = "Queued player-style proxy spawn (attempt " +
                        std::to_string(proxy.SpawnAttempts) + ")";
                    g_spawnQueue.push_back(peer.PlayerId);
                }

                if (worldReady && freshTransform && proxy.TransformComponent)
                {
                    if (!std::isfinite(proxy.Target.X) || !std::isfinite(proxy.Target.Y) || !std::isfinite(proxy.Target.Z)) continue;
                    MotionBuffer::Pose shown{};
                    if (!proxy.Motion.Get(MotionBuffer::Now(), shown)) continue;
                    proxy.RenderPosition = { shown.Position[0], shown.Position[1], shown.Position[2] };
                    proxy.HasRenderRotation = shown.HasRotation;
                    if (shown.HasRotation) std::memcpy(proxy.RenderRotation, shown.Rotation, sizeof(proxy.RenderRotation));
                    moves.push_back({ peer.PlayerId, proxy.TransformComponent, proxy.RenderPosition });
                    moves.back().HasRotation = shown.HasRotation;
                    for (unsigned i = 0; i < 4; ++i) moves.back().Rotation[i] = proxy.RenderRotation[i];
                }
            }

            for (auto& pair : g_proxies)
            {
                if (!activeIds.count(pair.first))
                {
                    pair.second.Connected = false;
                    pair.second.SpawnQueued = false;
                }
            }
            g_spawnQueue.erase(std::remove_if(g_spawnQueue.begin(), g_spawnQueue.end(),
                [&activeIds](std::uint32_t id) { return !activeIds.count(id); }), g_spawnQueue.end());

            std::size_t visible = 0;
            for (const auto& pair : g_proxies)
            {
                if (pair.second.Connected && pair.second.TransformComponent)
                    ++visible;
            }

            if (!worldReady)
            {
                g_status = "Remote peers retained; waiting for local world/runtime";
            }
            else if (activeIds.empty())
            {
                g_status = localSpace ? "Waiting for remote players in the same space" : "Waiting for local space identity";
            }
            else
            {
                g_status = "Remote targets: " + std::to_string(activeIds.size()) +
                    ", player-style proxies: " + std::to_string(visible);
            }
        }

        // Park departed players instead of destroying them (see g_parked).
        std::vector<std::uint32_t> departures;
        std::vector<std::pair<std::uint32_t, uintptr_t>> hide;
        if (worldReady)
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            for (auto it = g_proxies.begin(); it != g_proxies.end();)
                if (it->second.Connected) ++it;
                else { ParkProxyLocked(it->second); departures.push_back(it->first); it = g_proxies.erase(it); }
            for (auto it = g_parked.begin(); it != g_parked.end();)
            {
                if (!ParkedAlive(*it)) { it = g_parked.erase(it); continue; }
                if (now >= it->NextMove) { it->NextMove = now + 1000; hide.push_back({ it->Value.ObjectHandle, it->Value.RuntimeObject }); }
                ++it;
            }
        }
        for (const auto id : departures)
        {
            MotionReplication::InvalidateRemoteController(id);
            PlayerLifecycleSync::NotifyProxyRemoved(id);
            Logger::WriteFormat(Logger::Level::Info, "Departed player %u hidden; actor kept for reuse", id);
        }
        for (const auto& parked : hide)
        {
            NetworkManager::Vec3 here{};
            const auto transform = EngineRuntime::GetComponent(parked.second, 6, true);
            const auto local = PositionTracker::GetTransformComponent();
            if (!transform || !local || transform == local || !EngineRuntime::Read(local + 0x24, here)) continue;
            const EngineVec4 away{ here.X, here.Y, here.Z - kParkedDepth, 1.0f };
            if (CallSetWorldPosition(transform, away)) RefreshRenderTransform(EngineRuntime::GetComponent(parked.second, 7, true));
        }

        for (const auto id : recoveredPlayers)
        {
            MotionReplication::InvalidateRemoteController(id);
            PlayerLifecycleSync::NotifyProxyRemoved(id);
            Logger::WriteFormat(Logger::Level::Info, "Remote player %u runtime recovery refreshed visual/motion state", id);
        }

        {
            std::uint32_t bodies[16]{}; std::size_t count = 0;
            std::lock_guard<std::mutex> lock(g_mutex);
            if (worldReady)
            {
                for (const auto& pair : g_proxies)
                    if (pair.second.ObjectHandle && pair.second.TransformComponent && count < std::size(bodies)) bodies[count++] = pair.second.ObjectHandle;
                for (const auto& parked : g_parked)
                    if (parked.Value.ObjectHandle && count < std::size(bodies)) bodies[count++] = parked.Value.ObjectHandle;
            }
            MotionReplication::SetFriendBodies(bodies, count);
        }

        for (const auto& move : moves)
        {
            const auto handle = GetProxyObjectHandle(move.PlayerId);
            const auto runtime = EngineRuntime::ResolveActorHandle(handle);
            if (!runtime || EngineRuntime::GetComponent(runtime, 6) != move.Transform) continue;
            float current[8]{};
            if (!EngineRuntime::ReadBytes(move.Transform + 0x24, current, sizeof(current))) continue;
            const bool moved = std::fabs(current[0] - move.Target.X) > 0.01f ||
                std::fabs(current[1] - move.Target.Y) > 0.01f || std::fabs(current[2] - move.Target.Z) > 0.01f;
            float rotationDelta = 0, oppositeDelta = 0;
            for (unsigned i = 0; i < 4; ++i)
            {
                rotationDelta += std::fabs(current[4 + i] - move.Rotation[i]);
                oppositeDelta += std::fabs(current[4 + i] + move.Rotation[i]);
            }
            const bool turned = move.HasRotation && rotationDelta > 0.0001f && oppositeDelta > 0.0001f;
            if (turned) ApplyRotation(move.Transform, move.Rotation);
            if (moved) MoveProxy(move.PlayerId, move.Transform, move.Target);
            unsigned char matrix[0x30]{};
            if (EngineRuntime::ReadBytes(move.Transform + 0x54, matrix, sizeof(matrix)))
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                const auto it = g_proxies.find(move.PlayerId);
                if (it != g_proxies.end() && it->second.TransformComponent == move.Transform &&
                    it->second.ObjectHandle == handle)
                {
                    std::memcpy(it->second.PublishedMatrix, matrix, sizeof(matrix));
                    it->second.MatrixPublishedAt = now;
                }
            }
            // Visual loading/animation may dirty the render tree even when
            // the peer stands still. Always publish the authoritative C6 pose.
            RefreshRenderTransform(EngineRuntime::GetComponent(runtime, 7));
        }
    }

    std::size_t GetVisibleProxyCount()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        std::size_t count = 0;
        for (const auto& pair : g_proxies)
        {
            if (pair.second.TransformComponent)
                ++count;
        }
        return count;
    }

    std::uint32_t GetProxyObjectHandle()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto id = FirstProxyIdLocked();
        return id ? g_proxies[id].ObjectHandle : 0;
    }

    uintptr_t GetProxyRuntimeObject()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto id = FirstProxyIdLocked();
        return id ? g_proxies[id].RuntimeObject : 0;
    }

    uintptr_t GetProxyTransformComponent()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto id = FirstProxyIdLocked();
        return id ? g_proxies[id].TransformComponent : 0;
    }

    uintptr_t GetProxyActorStateComponent()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto id = FirstProxyIdLocked();
        return id ? g_proxies[id].ActorStateComponent : 0;
    }

    uintptr_t GetProxyAppearanceComponent()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto id = FirstProxyIdLocked();
        return id ? g_proxies[id].AppearanceComponent : 0;
    }

    std::uint32_t GetProxyObjectHandle(std::uint32_t playerId)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto it = g_proxies.find(playerId);
        return it == g_proxies.end() ? 0 : it->second.ObjectHandle;
    }

    uintptr_t GetProxyRuntimeObject(std::uint32_t playerId)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto it = g_proxies.find(playerId);
        return it == g_proxies.end() ? 0 : it->second.RuntimeObject;
    }

    uintptr_t GetProxyTransformComponent(std::uint32_t playerId)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto it = g_proxies.find(playerId);
        return it == g_proxies.end() ? 0 : it->second.TransformComponent;
    }

    uintptr_t GetProxyActorStateComponent(std::uint32_t playerId)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto it = g_proxies.find(playerId);
        return it == g_proxies.end() ? 0 : it->second.ActorStateComponent;
    }

    uintptr_t GetProxyAppearanceComponent(std::uint32_t playerId)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto it = g_proxies.find(playerId);
        return it == g_proxies.end() ? 0 : it->second.AppearanceComponent;
    }

    std::uint32_t GetProxyActorStateHandle(std::uint32_t playerId)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto it = g_proxies.find(playerId);
        return it == g_proxies.end() ? 0 : it->second.ActorStateHandle;
    }

    ProxyDiagnostics GetProxyDiagnostics(std::uint32_t playerId)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto it = g_proxies.find(playerId);
        return it == g_proxies.end() ? ProxyDiagnostics{} : BuildDiagnostics(it->second);
    }

    std::vector<std::uint32_t> GetActiveProxyPlayerIds()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        std::vector<std::uint32_t> result;
        result.reserve(g_proxies.size());
        for (const auto& pair : g_proxies)
        {
            const auto& proxy = pair.second;
            if (proxy.Connected && proxy.ObjectHandle && proxy.RuntimeObject)
                result.push_back(pair.first);
        }
        return result;
    }

    bool RefreshProxyRuntimeState(std::uint32_t playerId)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto it = g_proxies.find(playerId);
        if (it == g_proxies.end())
            return false;

        auto& proxy = it->second;
        if (!proxy.ObjectHandle)
            return false;

        const uintptr_t runtimeObject = EngineRuntime::ResolveActorHandle(proxy.ObjectHandle);
        if (!runtimeObject || !EngineRuntime::IsActiveObject(runtimeObject))
            return false;

        proxy.RuntimeObject = runtimeObject;
        proxy.TransformComponent = EngineRuntime::GetComponent(runtimeObject, 6, true);
        proxy.ActorStateComponent = EngineRuntime::GetComponent(runtimeObject, 7, true);
        proxy.EquipmentComponent = EngineRuntime::GetComponent(runtimeObject, 9, true);
        proxy.AppearanceComponent = EngineRuntime::GetComponent(runtimeObject, 7, true);
        proxy.RigSwapComponent = EngineRuntime::GetComponent(runtimeObject, 42, false);

        proxy.ActorStateHandle = 0;
        if (proxy.ActorStateComponent)
            EngineRuntime::Read(proxy.ActorStateComponent + 0x9C, proxy.ActorStateHandle);

        proxy.ActorStateResolved = proxy.ActorStateHandle >= 2;
        return proxy.TransformComponent != 0;
    }

#ifdef AMALUR_TEST_HOOKS
    void TestPlace(float x, float y, float z, bool body)
    {
        const auto transform = PositionTracker::GetTransformComponent();
        if (!EngineRuntime::IsActiveComponent(transform)) return;
        if (body) PlaceLocalPlayer(transform, EngineVec4{ x, y, z, 1.0f });
        else CallSetWorldPosition(transform, EngineVec4{ x, y, z, 1.0f });
    }
#endif

    std::string GetStatusText()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_status;
    }

}
