#include "visual/MotionReplication.h"

#include "engine/EngineRuntime.h"
#include "core/Logger.h"
#include "MinHook.h"
#include "network/NetworkManager.h"
#include "player/PositionTracker.h"
#include "player/RemotePlayerManager.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <array>
#include <deque>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <mutex>
#include <string>
#include <cstring>
#include <cmath>
#include <map>

namespace
{
    constexpr uintptr_t kIdaImageBase = 0x00400000;
    constexpr uintptr_t kMotionRequestIda = 0x00D405C0; // committed queue consumption
    constexpr uintptr_t kActorStateManagerGlobalIda = 0x019FDF54;
    constexpr uintptr_t kActorStateEntriesOffset = 0xC4;
    constexpr uintptr_t kActorStateCountOffset = 0xC8;
    constexpr uintptr_t kActorStateHandleOffset = 0x9C;
    constexpr uintptr_t kControllerQueueOffset = 0x14;
    constexpr uintptr_t kControllerA8Offset = 0xA8;
    constexpr uintptr_t kControllerACOffset = 0xAC;
    constexpr uintptr_t kControllerB4Offset = 0xB4;
    constexpr unsigned int kActorStateComponentId = 7;
    constexpr int kMaxActorStateEntries = 8192;
    constexpr int kMaxIncomingMotionPerPump = 6;
    constexpr int kMaxOutgoingMotionPerPump = 6;
    constexpr std::size_t kMaxQueuedOutgoingMotion = 64;
    constexpr ULONGLONG kLocalControllerRefreshMs = 250;
    constexpr ULONGLONG kNetworkCacheRefreshMs = 100;
    constexpr ULONGLONG kDiagnosticLogIntervalMs = 10000;
    constexpr bool kEnableMotionHook = true;

    struct NativeBlend { float Values[6]{}; std::uint8_t Enabled = 0; std::uint8_t Padding[3]{}; };
    static_assert(sizeof(NativeBlend) == 28);
    // D1D5D0: ECX=rig asset, five stack arguments, RET 14h. These local
    // pointers and resource handles never cross the network.
    struct NativeRequest
    {
        std::uint32_t Owner = 0;
        int ResourceA = 0, ResourceB = 0;
        std::uint32_t Hash = 0, PreviousHash = 0;
        std::int32_t Variants[4]{ -1, -1, -1, -1 };
        float Weights[4]{ 1, 0, 0, 0 };
        std::uint32_t ActorHandle = 0, StartOffset = 0;
        float Speed = 1;
        NativeBlend Blend{};
        std::uint32_t Callback[2]{};
        int Catalog = 0, CatalogIndex = -1;
        std::uint8_t Flag = 0, Padding[3]{};
    };
    static_assert(sizeof(NativeRequest) == 0x70);
    static_assert(offsetof(NativeRequest, Catalog) == 0x64);
    using MotionRequestFn = void(__thiscall*)(void*, const NativeRequest*, int, int, void*, std::uint32_t*);
    MotionRequestFn oMotionRequest = nullptr;
    using ConsumeMotionFn = int(__thiscall*)(void*, int, int, unsigned, std::uint32_t*);
    ConsumeMotionFn oConsumeMotion = nullptr;
    void* g_hookTarget = nullptr;
    using LayerEndFn = int(__thiscall*)(void*, unsigned, void*, void*, int);
    LayerEndFn oLayerEnd = nullptr;
    void* g_layerEndTarget = nullptr;
    using BehaviorUpdateFn = void(__thiscall*)(void*, std::uint32_t);
    BehaviorUpdateFn oBehaviorUpdate = nullptr;
    BehaviorUpdateFn oMovementUpdate = nullptr;
    void* g_movementTarget = nullptr;
    void* g_behaviorTarget = nullptr;
    struct WorldPlayback
    {
        uintptr_t Object = 0;
        std::uint32_t Handle = 0, Space = 0;
        ULONGLONG Received = 0;
        AmalurNet::WorldMotionState State{};
    };
    std::map<uintptr_t, WorldPlayback> g_worldPlayback; // frame thread only
    std::map<uintptr_t, ULONGLONG> g_worldRetryAfter;
    std::atomic<DWORD> g_worldThread{0};
    std::atomic<unsigned> g_worldBehaviorHeld{0}, g_worldMovementHeld{0}, g_worldQueueCancelled{0};
    struct AuthorityLease { uintptr_t Object; std::uint32_t Handle, Space; ULONGLONG Received; };
    std::mutex g_authorityMutex;
    std::map<uintptr_t, AuthorityLease> g_authority;
    void DropAuthority(uintptr_t controller)
    {
        std::lock_guard<std::mutex> lock(g_authorityMutex);
        g_authority.erase(controller);
    }
    thread_local bool g_discardingWorldQueue = false;

    std::atomic<bool> g_hookInstalled{ false };
    std::atomic<std::uint32_t> g_packetSequence{ 0 };
    std::atomic<std::uint32_t> g_lastHash{ 0 };
    std::atomic<std::uint32_t> g_lastSequence{ 0 };
    std::atomic<std::uint64_t> g_sentPackets{ 0 };
    std::atomic<std::uint64_t> g_receivedPackets{ 0 };
    std::atomic<std::uint64_t> g_droppedPackets{ 0 };
    std::atomic<std::uint64_t> g_replayCount{ 0 };
    std::atomic<int> g_localActorStateIndex{ -1 };
    std::atomic<int> g_remoteActorStateIndex{ -1 };

    // These are the only controller caches the clip-queue hook reads. They are populated on
    // the render/game thread so the hook never scans actor-state memory.
    std::atomic<uintptr_t> g_localControllerFast{ 0 };
    std::atomic<std::uint32_t> g_localPlayerIdFast{ 0 };
    std::atomic<bool> g_canSendMotionFast{ false };

    std::mutex g_stateMutex;
    uintptr_t g_localRuntimeObject = 0;
    uintptr_t g_localController = 0;
    uintptr_t g_lastRemoteController = 0;
    uintptr_t g_lastRemoteRuntimeObject = 0;
    std::uint32_t g_lastRemoteActorNetId = 0;
    uintptr_t g_localActorStateEntry = 0;
    uintptr_t g_remoteActorStateEntry = 0;
    uintptr_t g_remoteActorStateComponent = 0;
    std::uint32_t g_remoteActorStateHandle = 0;
    uintptr_t g_localControllerQueue = 0;
    uintptr_t g_remoteControllerQueue = 0;
    std::uint32_t g_localControllerA8 = 0;
    std::uint32_t g_localControllerAC = 0;
    std::uint32_t g_localControllerB4 = 0;
    std::uint32_t g_remoteControllerA8 = 0;
    std::uint32_t g_remoteControllerAC = 0;
    std::uint32_t g_remoteControllerB4 = 0;
    std::string g_status = "Motion hook not initialized";

    std::mutex g_outgoingMutex;
    std::array<NetworkManager::MotionEventPacket, kMaxQueuedOutgoingMotion> g_outgoingMotion{};
    std::size_t g_outgoingReadIndex = 0;
    std::size_t g_outgoingCount = 0;
    std::array<NetworkManager::MotionEventPacket, 8> g_latestMotion{}; // protected by outgoing mutex
    ULONGLONG g_nextStateResend = 0;
    struct AppliedMotion
    {
        uintptr_t Controller = 0;
        std::uint32_t Sequence = 0;
        NetworkManager::MotionEventPacket Packet{};
    };
    std::map<std::pair<std::uint32_t, std::uint8_t>, AppliedMotion> g_appliedMotion; // render thread only
    std::atomic<std::uint64_t> g_hookCalls{ 0 }, g_localRequests{ 0 };


    // Render-thread-only staging; network ingress timestamps prevent old attacks
    // from replaying after a long pause or delayed proxy creation.
    std::deque<NetworkManager::MotionEventPacket> g_pendingIncoming;
    ULONGLONG g_lastMotionSummary = 0;
    ULONGLONG g_nextLocalControllerRefresh = 0;
    ULONGLONG g_nextNetworkCacheRefresh = 0;
    ULONGLONG g_lastLocalControllerDiagnostic = 0;
    ULONGLONG g_lastRemoteControllerLog = 0;
    ULONGLONG g_lastReplayDropLog = 0;

    thread_local bool g_applyingRemoteMotion = false;

    uintptr_t RuntimeAddress(uintptr_t idaAddress)
    {
        static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        return (base && idaAddress >= kIdaImageBase)
            ? base + (idaAddress - kIdaImageBase)
            : 0;
    }

    template <typename T>
    bool SafeRead(uintptr_t address, T& value)
    {
        value = {};
        return EngineRuntime::Read(address, value);
    }

    bool IsReadableObject(uintptr_t address)
    {
        std::uint32_t ignored = 0;
        return SafeRead(address, ignored);
    }

    void SetStatus(const std::string& status)
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_status = status;
    }

    bool ReadActorStateTable(uintptr_t& entries, int& count)
    {
        entries = 0;
        count = 0;

        uintptr_t manager = 0;
        if (!SafeRead(RuntimeAddress(kActorStateManagerGlobalIda), manager) || !manager)
            return false;

        if (!SafeRead(manager + kActorStateEntriesOffset, entries) || !entries ||
            !SafeRead(manager + kActorStateCountOffset, count) ||
            count <= 0 || count > kMaxActorStateEntries)
        {
            return false;
        }

        return true;
    }

    uintptr_t ResolveActorStateEntryFromHandle(std::uint32_t handle, int* outIndex = nullptr)
    {
        uintptr_t entries = 0;
        int count = 0;
        if (!ReadActorStateTable(entries, count) ||
            handle >= static_cast<std::uint32_t>(count))
        {
            return 0;
        }

        uintptr_t entry = 0;
        if (!SafeRead(entries + static_cast<uintptr_t>(handle) * sizeof(uintptr_t), entry) ||
            !entry)
        {
            return 0;
        }

        if (outIndex)
            *outIndex = static_cast<int>(handle);
        return entry;
    }

    void ReadControllerFields(
        uintptr_t controller,
        uintptr_t& queue,
        std::uint32_t& valueA8,
        std::uint32_t& valueAC,
        std::uint32_t& valueB4)
    {
        queue = controller ? controller + kControllerQueueOffset : 0;
        valueA8 = 0;
        valueAC = 0;
        valueB4 = 0;
        if (!controller)
            return;

        SafeRead(controller + kControllerA8Offset, valueA8);
        SafeRead(controller + kControllerACOffset, valueAC);
        SafeRead(controller + kControllerB4Offset, valueB4);
    }

    void ClearLocalControllerCache(const char* status)
    {
        g_localControllerFast.store(0, std::memory_order_release);
        g_localActorStateIndex.store(-1, std::memory_order_release);

        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_localRuntimeObject = 0;
        g_localController = 0;
        g_localActorStateEntry = 0;
        g_localControllerQueue = 0;
        g_localControllerA8 = 0;
        g_localControllerAC = 0;
        g_localControllerB4 = 0;
        if (status)
            g_status = status;
    }

    void SeedDefaultMotion(uintptr_t controller);

    void AdoptLocalController(
        uintptr_t runtimeObject,
        uintptr_t controller,
        int actorStateIndex,
        uintptr_t actorStateEntry)
    {
        if (!runtimeObject || !controller)
            return;

        uintptr_t queue = 0;
        std::uint32_t valueA8 = 0;
        std::uint32_t valueAC = 0;
        std::uint32_t valueB4 = 0;
        ReadControllerFields(controller, queue, valueA8, valueAC, valueB4);

        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            changed = g_localRuntimeObject != runtimeObject ||
                g_localController != controller ||
                g_localActorStateEntry != actorStateEntry;

            g_localRuntimeObject = runtimeObject;
            g_localController = controller;
            g_localActorStateEntry = actorStateEntry;
            g_localControllerQueue = queue;
            g_localControllerA8 = valueA8;
            g_localControllerAC = valueAC;
            g_localControllerB4 = valueB4;
            g_status = "Local Component-7 motion controller cached";
        }

        g_localActorStateIndex.store(actorStateIndex, std::memory_order_release);
        if (changed)
        {
            // Seed before publishing this controller to the hook, so an actual
            // first transition cannot be overwritten by our idle seed.
            g_localControllerFast.store(0, std::memory_order_release);
            SeedDefaultMotion(controller);
        }
        g_localControllerFast.store(controller, std::memory_order_release);

        // This log is emitted only when the verified cached controller changes.
        // No table scan occurs before it.
        if (changed)
        {
            Logger::WriteFormat(
                Logger::Level::Success,
                "Motion local controller cached: controller=0x%08X actorState=%d entry=0x%08X A8=0x%08X AC=0x%08X B4=0x%08X source=Component7",
                static_cast<unsigned int>(controller),
                actorStateIndex,
                static_cast<unsigned int>(actorStateEntry),
                valueA8,
                valueAC,
                valueB4);
        }
    }

    void RefreshLocalControllerCache()
    {
        const ULONGLONG now = GetTickCount64();
        if (now < g_nextLocalControllerRefresh)
            return;
        g_nextLocalControllerRefresh = now + kLocalControllerRefreshMs;

        if (!PositionTracker::HasPosition())
        {
            if (g_localControllerFast.load(std::memory_order_acquire) != 0)
                ClearLocalControllerCache("Waiting for local player runtime");
            return;
        }

        const uintptr_t runtimeObject = PositionTracker::GetRuntimeObject();
        if (!runtimeObject)
        {
            if (g_localControllerFast.load(std::memory_order_acquire) != 0)
                ClearLocalControllerCache("Waiting for local player runtime");
            return;
        }

        const uintptr_t actorStateComponent = EngineRuntime::GetComponent(
            runtimeObject, kActorStateComponentId, true);
        std::uint32_t actorStateHandle = 0;
        if (!actorStateComponent ||
            !EngineRuntime::Read(actorStateComponent + kActorStateHandleOffset, actorStateHandle) ||
            actorStateHandle < 2)
        {
            ClearLocalControllerCache("Waiting for current render controller");
            if (now - g_lastLocalControllerDiagnostic >= kDiagnosticLogIntervalMs)
            {
                g_lastLocalControllerDiagnostic = now;
                Logger::WriteFormat(
                    Logger::Level::Debug,
                    "Motion local controller pending: object=0x%08X c7=0x%08X stateHandle=0x%08X",
                    static_cast<unsigned int>(runtimeObject),
                    static_cast<unsigned int>(actorStateComponent),
                    actorStateHandle);
            }
            return;
        }

        int actorStateIndex = -1;
        const uintptr_t actorStateEntry = ResolveActorStateEntryFromHandle(
            actorStateHandle, &actorStateIndex);
        const uintptr_t controller = EngineRuntime::ActorStateController(actorStateEntry);

        if (!controller || !IsReadableObject(controller))
        {
            ClearLocalControllerCache("Waiting for current render controller");
            if (now - g_lastLocalControllerDiagnostic >= kDiagnosticLogIntervalMs)
            {
                g_lastLocalControllerDiagnostic = now;
                Logger::WriteFormat(
                    Logger::Level::Debug,
                    "Motion local controller pending: stateHandle=0x%08X entry=0x%08X",
                    actorStateHandle,
                    static_cast<unsigned int>(actorStateEntry));
            }
            return;
        }

        AdoptLocalController(runtimeObject, controller, actorStateIndex, actorStateEntry);
    }

    void RefreshNetworkFastState()
    {
        const ULONGLONG now = GetTickCount64();
        if (now < g_nextNetworkCacheRefresh)
            return;
        g_nextNetworkCacheRefresh = now + kNetworkCacheRefreshMs;

        const NetworkManager::Mode mode = NetworkManager::GetMode();
        if (mode == NetworkManager::Mode::Offline)
        {
            g_localPlayerIdFast.store(0, std::memory_order_release);
            g_canSendMotionFast.store(false, std::memory_order_release);
            return;
        }

        const NetworkManager::Stats stats = NetworkManager::GetStats();
        g_localPlayerIdFast.store(stats.LocalPlayerId, std::memory_order_release);
        g_canSendMotionFast.store(
            stats.LocalPlayerId != 0 && stats.ConnectedPeers != 0,
            std::memory_order_release);
    }

    bool IsLocalControllerFast(void* controller)
    {
        if (g_applyingRemoteMotion || !controller)
            return false;

        const uintptr_t cached = g_localControllerFast.load(std::memory_order_acquire);
        return cached != 0 && cached == reinterpret_cast<uintptr_t>(controller);
    }

    bool TryQueueOutgoingMotion(const NetworkManager::MotionEventPacket& packet, const std::uint32_t* expectedSequence = nullptr)
    {
        // Never wait inside the game hook. If the render thread owns this tiny
        // queue for a moment, drop this animation event instead of stalling.
        std::unique_lock<std::mutex> lock(g_outgoingMutex, std::try_to_lock);
        if (!lock.owns_lock())
            return false;

        // State updates may be identical, but committed playback starts must
        // retain their own serial even when repeating the same sword swing.
        const auto& previous = g_latestMotion[packet.Animation.Track];
        if (expectedSequence && previous.PacketSequence != *expectedSequence) return false;
        if (!packet.Animation.PlaybackStarted && previous.MotionHash == packet.MotionHash &&
            previous.RequestedVariant == packet.RequestedVariant &&
            previous.ParameterA == packet.ParameterA && previous.ParameterB == packet.ParameterB && previous.FlagA == packet.FlagA &&
            std::memcmp(&previous.Animation, &packet.Animation, sizeof(packet.Animation)) == 0)
            return true;

        if (g_outgoingCount == kMaxQueuedOutgoingMotion)
        {
            g_outgoingReadIndex =
                (g_outgoingReadIndex + 1) % kMaxQueuedOutgoingMotion;
            --g_outgoingCount;
        }

        const std::size_t writeIndex =
            (g_outgoingReadIndex + g_outgoingCount) % kMaxQueuedOutgoingMotion;
        g_latestMotion[packet.Animation.Track] = packet;
        g_outgoingMotion[writeIndex] = packet;
        ++g_outgoingCount;
        return true;
    }

    bool TryPopOutgoingMotion(NetworkManager::MotionEventPacket& packet)
    {
        std::lock_guard<std::mutex> lock(g_outgoingMutex);
        if (g_outgoingCount == 0)
            return false;

        packet = g_outgoingMotion[g_outgoingReadIndex];
        g_outgoingReadIndex =
            (g_outgoingReadIndex + 1) % kMaxQueuedOutgoingMotion;
        --g_outgoingCount;
        return true;
    }

    // Key conversion is bounded native registry lookup, with no asset loading.
    std::uint32_t ResourceKey(int handle, unsigned category)
    {
        if (handle < 2 || handle > 32767) return 0;
        std::uint32_t descriptor = static_cast<std::uint32_t>(handle) | (category << 16);
        using Key = std::uint32_t(__thiscall*)(void*);
        return reinterpret_cast<Key>(RuntimeAddress(0x00A6FE10))(&descriptor);
    }

    bool CaptureRequestValues(void* controller, int resourceA, int resourceB,
        const NativeBlend* blend, AmalurNet::AnimationRequest* out)
    {
        __try
        {
            out->RigKey = ResourceKey(*reinterpret_cast<int*>(
                reinterpret_cast<uintptr_t>(controller) + 0xA4), 7);
            out->ResourceKeyA = ResourceKey(resourceA, 8);
            out->ResourceKeyB = ResourceKey(resourceB, 8);
            if (!out->RigKey || (resourceA >= 2 && !out->ResourceKeyA) ||
                (resourceB >= 2 && !out->ResourceKeyB) || !blend) return false;
            // C8B3B0 initializes only Enabled. Other fields may be uninitialized
            // when disabled, so do not copy them into a packet.
            out->BlendEnabled = blend->Enabled != 0;
            if (out->BlendEnabled)
            {
                std::memcpy(out->Blend, blend->Values, sizeof(out->Blend));
                for (const auto value : out->Blend) if (!std::isfinite(value)) return false;
            }
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    void SeedDefaultMotion(uintptr_t controller)
    {
        NetworkManager::MotionEventPacket packet{};
        NativeBlend blend{};
        if (CaptureRequestValues(reinterpret_cast<void*>(controller), 0, 0, &blend, &packet.Animation) &&
            SafeRead(controller + 0xB0, packet.MotionHash) && packet.MotionHash)
        {
            // D3F050's native default request. Seed a stationary newly joined
            // player even if its idle started before controller discovery.
            packet.RequestedVariant = -1;
            const float speed = 1;
            std::memcpy(&packet.ParameterA, &speed, sizeof(speed));
            packet.PacketSequence = ++g_packetSequence;
            packet.SenderTick = GetTickCount();
            packet.SpaceKey = EngineRuntime::GetActorSpaceKey(PositionTracker::GetObjectHandle());
        }
        std::lock_guard<std::mutex> lock(g_outgoingMutex);
        // Do not overwrite an event captured concurrently after adoption.
        if (g_latestMotion[0].PacketSequence && packet.PacketSequence &&
            AmalurNet::IsNewer(g_latestMotion[0].PacketSequence, packet.PacketSequence)) return;
        g_outgoingReadIndex = g_outgoingCount = 0;
        g_latestMotion = {};
        g_latestMotion[packet.Animation.Track] = packet;
        g_nextStateResend = 0;
    }

    bool CaptureStartedMotion(uintptr_t controller, int track, NetworkManager::MotionEventPacket* packet)
    {
        __try
        {
            const auto tracks = *reinterpret_cast<uintptr_t*>(controller + 0x60);
            const int count = *reinterpret_cast<int*>(controller + 0x64);
            if (!tracks || track < 0 || track >= count || track >= 8 || count > 64) return false;
            const auto queue = tracks + track * 0x5C + 4;
            const int capacity = *reinterpret_cast<int*>(queue + 8);
            const int read = *reinterpret_cast<int*>(queue + 0x14);
            const int queued = *reinterpret_cast<int*>(queue + 0x1C);
            const auto entries = *reinterpret_cast<uintptr_t*>(queue + 4);
            if (!entries || capacity <= 0 || capacity > 4096 || read < 0 || read >= capacity || queued <= 0 || queued > capacity) return false;
            // D405C0 consumes the HEAD, not the most recently enqueued tail.
            // Snapshot before native consumption frees the node.
            const auto node = *reinterpret_cast<uintptr_t*>(entries + read * 4);
            if (!node || !CaptureRequestValues(reinterpret_cast<void*>(controller),
                *reinterpret_cast<int*>(node + 0x30), *reinterpret_cast<int*>(node + 0x34),
                reinterpret_cast<const NativeBlend*>(node + 0x44), &packet->Animation)) return false;
            const int catalogHandle = *reinterpret_cast<int*>(node + 0x2C);
            packet->Animation.CatalogKey = ResourceKey(catalogHandle, 5);
            if (!packet->Animation.CatalogKey) return false;
            using Lookup = uintptr_t(__thiscall*)(void*, int, int);
            auto* manager = *reinterpret_cast<void**>(RuntimeAddress(0x019F4D44));
            const auto catalog = reinterpret_cast<Lookup>(RuntimeAddress(0x00A71E80))(manager, catalogHandle, 1);
            if (!catalog) return false;
            const int index = *reinterpret_cast<int*>(node + 4);
            const int namesCount = *reinterpret_cast<int*>(catalog + 4);
            const auto names = *reinterpret_cast<const std::uint32_t**>(catalog + 8);
            if (!names || index < 0 || namesCount <= index || namesCount > 65536) return false;
            packet->MotionHash = names[index];
            packet->FlagA = *reinterpret_cast<std::uint8_t*>(node + 0x68) & 1;
            packet->ParameterA = *reinterpret_cast<int*>(node + 0x28);
            packet->ParameterB = *reinterpret_cast<int*>(node + 0x38);
            packet->Animation.StartOffset = *reinterpret_cast<unsigned*>(node + 0x40);
            packet->Animation.Track = static_cast<std::uint8_t>(track);
            packet->Animation.PlaybackStarted = 1;
            std::memcpy(packet->Animation.Variants, reinterpret_cast<void*>(node + 8), 16);
            std::memcpy(packet->Animation.Weights, reinterpret_cast<void*>(node + 0x18), 16);
            packet->Animation.SelectedVariants = 1;
            packet->RequestedVariant = packet->Animation.Variants[0];
            AmalurNet::Packet check{};
            check.MotionHash = packet->MotionHash; check.ParameterA = packet->ParameterA; check.ParameterB = packet->ParameterB;
            check.FlagA = packet->FlagA; check.RequestedVariant = packet->RequestedVariant;
            std::memcpy(check.VisualData, &packet->Animation, sizeof(packet->Animation));
            return AmalurNet::ValidAnimation(check);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    uintptr_t WorldController(uintptr_t object)
    {
        const auto component = EngineRuntime::GetComponent(object, 7, true);
        std::uint32_t handle = 0;
        if (!component || !SafeRead(component + 0x9C, handle) || handle < 2) return 0;
        const auto entry = ResolveActorStateEntryFromHandle(handle);
        // Embedded object, not a pointer slot. D3FC20 uses LEA ECX,[ESI+44]
        // and the player controller paths use the same layout.
        const auto controller = EngineRuntime::ActorStateController(entry);
        return controller && IsReadableObject(controller) ? controller : 0;
    }

    bool g_physicsSnapVerified = false;

    bool WorldControlled(uintptr_t controller)
    {
        if (g_applyingRemoteMotion ||
            NetworkManager::GetMode() != NetworkManager::Mode::Client) return false;
        AuthorityLease lease{};
        {
            std::lock_guard<std::mutex> lock(g_authorityMutex);
            const auto found = g_authority.find(controller);
            if (found == g_authority.end()) return false;
            lease = found->second;
        }
        std::uint32_t actorSpace = 0;
        return GetTickCount64() - lease.Received <= 1500 &&
            lease.Handle != PositionTracker::GetObjectHandle() &&
            EngineRuntime::ResolveActorHandle(lease.Handle) == lease.Object &&
            EngineRuntime::IsActiveObject(lease.Object) && WorldController(lease.Object) == controller &&
            EngineRuntime::Read(lease.Object + 0xEC, actorSpace) && actorSpace == lease.Space &&
            EngineRuntime::GetActorDefinitionHandle(PositionTracker::GetRuntimeObject()) == lease.Space;
    }

    bool HoldBehavior(void* component, std::uint32_t againInMs = 250)
    {
        // F248B0 uses this exact scheduler for its own 250 ms sleep path.
        // Returning without rescheduling would strand AI after lease expiry.
        __try
        {
            using Schedule = void(__thiscall*)(void*, std::uint32_t);
            reinterpret_cast<Schedule>(RuntimeAddress(0x00F23ED0))(component, againInMs);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    void __fastcall hBehaviorUpdate(void* component, void*, std::uint32_t context)
    {
        std::uint32_t handle = 0;
        if (SafeRead(reinterpret_cast<uintptr_t>(component) + 0x18, handle))
        {
            const auto object = EngineRuntime::ResolveActorHandle(handle);
            if (object && EngineRuntime::GetComponent(object, 14, true) == reinterpret_cast<uintptr_t>(component) &&
                WorldControlled(WorldController(object)) && HoldBehavior(component))
                { ++g_worldBehaviorHeld; return; }
        }
        oBehaviorUpdate(component, context);
    }

    // A creature has a physics body besides the position it is shown at, and
    // the body keeps falling while its movement is held. Once released, the
    // movement update copied the body's position back: villagers dropped out of
    // the world and bodies flew away. PartMotion's own suspension marks bit 0
    // of +68 and snaps the body back on resume (FA5568..FA55AE). Do the same,
    // and keep the body in place meanwhile, for a death can take it over.
    void KeepPhysicsInPlace(void* movement, uintptr_t object)
    {
        const auto physics = EngineRuntime::GetComponent(object, 15, true);
        const auto transform = EngineRuntime::GetComponent(object, 6, true);
        if (!physics || !transform || !g_physicsSnapVerified) return;
        __try
        {
            *(reinterpret_cast<std::uint8_t*>(movement) + 0x68) |= 1;
            using Snap = void(__thiscall*)(void*, const void*);
            reinterpret_cast<Snap>(RuntimeAddress(0x00F3CC60))(reinterpret_cast<void*>(physics), reinterpret_cast<const void*>(transform + 0x24));
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    // The body pulls a player back unless both move together, inside the
    // player's own movement update. Marking the movement as suspended makes
    // this same update resume it and snap the body to the shown position.
    std::atomic<bool> g_placePending{ false };
    std::mutex g_placeMutex;
    float g_place[4]{};
    void TakePlace(float (&target)[4])
    {
        std::lock_guard<std::mutex> lock(g_placeMutex);
        std::memcpy(target, g_place, sizeof(target));
        g_placePending.store(false, std::memory_order_release);
    }
    void PlaceInMovementUpdate(void* movement, uintptr_t object)
    {
        const auto transform = EngineRuntime::GetComponent(object, 6, true);
#ifdef AMALUR_TEST_HOOKS
        Logger::WriteFormat(Logger::Level::Info, "Place: movement=%p transform=%08X body=%08X count=%d flags=%02X", movement, static_cast<unsigned>(transform),
            static_cast<unsigned>(EngineRuntime::GetComponent(object, 15, true)), *reinterpret_cast<int*>(reinterpret_cast<std::uint8_t*>(movement) + 0x64), *(reinterpret_cast<std::uint8_t*>(movement) + 0x68));
#endif
        if (!transform || !g_physicsSnapVerified) return;
        alignas(16) float target[4];
        TakePlace(target);
        __try
        {
            using SetPosition = void(__thiscall*)(void*, const void*);
            reinterpret_cast<SetPosition>(RuntimeAddress(0x00F5DD50))(reinterpret_cast<void*>(transform), target);
            if (*reinterpret_cast<int*>(reinterpret_cast<std::uint8_t*>(movement) + 0x64) == 0)
                *(reinterpret_cast<std::uint8_t*>(movement) + 0x68) |= 1;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    // Friends go where their own game says, but their physics body stayed where
    // they first appeared or fell out of the world. Every frame the movement
    // update pulled them to it and back, and once that body was far away the
    // engine stopped drawing them. Hold their movement and carry the body along.
    std::atomic<std::uint32_t> g_friends[16]{};
    bool IsFriend(std::uint32_t handle)
    {
        if (!handle) return false;
        for (const auto& value : g_friends)
        {
            const auto known = value.load(std::memory_order_acquire);
            if (known == handle) return true;
            if (!known) return false;
        }
        return false;
    }

    // Holding the AI alone is not enough: movement it queued earlier, and root
    // motion of replayed clips, is still integrated by PartMotion on a worker
    // thread. That dragged actors along the client's own path for seconds at a
    // time, fighting the host position every frame.
    void __fastcall hMovementUpdate(void* component, void*, std::uint32_t context)
    {
        std::uint32_t handle = 0;
        if (SafeRead(reinterpret_cast<uintptr_t>(component) + 0x18, handle))
        {
            const auto object = EngineRuntime::ResolveActorHandle(handle);
            if (object && g_physicsSnapVerified && IsFriend(handle) && HoldBehavior(component, 1))
                { KeepPhysicsInPlace(component, object); return; }
            if (object && WorldControlled(WorldController(object)) && HoldBehavior(component))
                { KeepPhysicsInPlace(component, object); ++g_worldMovementHeld; return; }
            if (object && g_placePending.load(std::memory_order_acquire) && handle == PositionTracker::GetObjectHandle())
                PlaceInMovementUpdate(component, object);
        }
        oMovementUpdate(component, context);
    }

    // The base layer of an actor another machine animates. When its clip ran out
    // before the message with the next one arrived, the engine removed the whole
    // layer and the body fell into its bind pose for a frame or more, at every
    // step of a walk. CD12D0 answers how soon a layer is over (-1: not yet).
    // With nothing queued behind it the answer is "not yet": the engine then
    // keeps the clip's last pose, and ends it as usual once a new clip waits.
    std::atomic<unsigned> g_layersHeld{0};
    std::atomic<uintptr_t> g_friendControllers[16]{}; // refreshed every frame, only ever compared
    bool HeldBaseLayer(uintptr_t track, uintptr_t clips)
    {
        const auto controller = clips - 0x14;
        uintptr_t tracks = 0;
        std::uint32_t queued = 0;
        if (!SafeRead(controller + 0x60, tracks) || tracks != track || !SafeRead(track + 0x20, queued) || queued) return false;
        for (const auto& value : g_friendControllers) if (value.load(std::memory_order_acquire) == controller) return true;
        if (NetworkManager::GetMode() != NetworkManager::Mode::Client) return false;
        std::lock_guard<std::mutex> lock(g_authorityMutex);
        const auto found = g_authority.find(controller);
        return found != g_authority.end() && GetTickCount64() - found->second.Received <= 1500;
    }
    int __fastcall hLayerEnd(void* track, void*, unsigned step, void* rig, void* clips, int flag)
    {
        const int left = oLayerEnd(track, step, rig, clips, flag);
        if (left < 0 || !clips || !HeldBaseLayer(reinterpret_cast<uintptr_t>(track), reinterpret_cast<uintptr_t>(clips))) return left;
        *reinterpret_cast<int*>(reinterpret_cast<uintptr_t>(track) + 0x58) = -1;
        ++g_layersHeld;
        return -1;
    }

    bool DiscardLocalWorldQueue(uintptr_t controller, int track)
    {
        __try
        {
            const auto tracks = *reinterpret_cast<uintptr_t*>(controller + 0x60);
            const int count = *reinterpret_cast<int*>(controller + 0x64);
            if (track < 0 || track >= 64 || count < 0 || count > 64) return false;
            if (track >= count) return true; // replay will create a missing track
            if (!tracks) return false;
            using Clear = void(__thiscall*)(void*);
            reinterpret_cast<Clear>(RuntimeAddress(0x00CE6910))(
                reinterpret_cast<void*>(tracks + track * 0x5C + 4));
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    int __fastcall hConsumeMotion(void* controller, void*, int track, int mode,
        unsigned timeOffset, std::uint32_t* output)
    {
        // A client graph may still queue locomotion after its behavior decision
        // is suspended. Free that local queue through the native owner; host
        // replay bypasses this guard and active clips continue to advance.
        // Queue mutation stays on the existing replay thread; do not clear
        // queues concurrently from newly admitted behavior worker callbacks.
        if (GetCurrentThreadId() == g_worldThread.load() && !g_discardingWorldQueue && WorldControlled(reinterpret_cast<uintptr_t>(controller)))
        {
            g_discardingWorldQueue = true;
            const bool discarded = DiscardLocalWorldQueue(reinterpret_cast<uintptr_t>(controller), track);
            g_discardingWorldQueue = false;
            if (discarded) { ++g_worldQueueCancelled; return 0; }
        }
        ++g_hookCalls;
        NetworkManager::MotionEventPacket packet{};
        const bool captured = IsLocalControllerFast(controller) &&
            CaptureStartedMotion(reinterpret_cast<uintptr_t>(controller), track, &packet);
        const int result = oConsumeMotion(controller, track, mode, timeOffset, output);
        if (!captured) return result;
        ++g_localRequests;
        packet.ActorNetId = g_localPlayerIdFast.load(std::memory_order_acquire);
        packet.PacketSequence = ++g_packetSequence;
        packet.SenderTick = GetTickCount();
        packet.SpaceKey = EngineRuntime::GetActorSpaceKey(PositionTracker::GetObjectHandle());
        g_lastHash.store(packet.MotionHash, std::memory_order_release);
        g_lastSequence.store(packet.PacketSequence, std::memory_order_release);
        // Every consumption is a new onset, even for identical repeated attacks.
        // Retransmission of this event retains its serial and is deduplicated.
        if (!TryQueueOutgoingMotion(packet)) ++g_droppedPackets;
        return result;
    }

    uintptr_t ResolveRemoteController(std::uint32_t actorNetId)
    {
        const uintptr_t localControllerSnapshot =
            g_localControllerFast.load(std::memory_order_acquire);

        const uintptr_t runtimeObject = RemotePlayerManager::GetProxyRuntimeObject(actorNetId);
        const uintptr_t actorStateComponent =
            RemotePlayerManager::GetProxyActorStateComponent(actorNetId);
        std::uint32_t actorStateHandle =
            RemotePlayerManager::GetProxyActorStateHandle(actorNetId);

        if (!runtimeObject)
        {
            SetStatus("Remote motion waiting for visible proxy");
            return 0;
        }

        // Resolve the current C7 handle on every replay: a readable cached
        // controller can belong to a render tree which has already been replaced.
        actorStateHandle = 0;
        if (!EngineRuntime::IsActiveObject(runtimeObject) ||
            EngineRuntime::GetComponent(runtimeObject, 7) != actorStateComponent)
            return 0;
        if (actorStateComponent)
            SafeRead(actorStateComponent + kActorStateHandleOffset, actorStateHandle);

        // Verified direct path only. The old fallback scanned every actor-state
        // entry and hundreds of bytes inside entries, which is what caused the
        // multi-second freezes seen beside the old "controller resolved" log.
        if (actorStateHandle >= 2)
        {
            int directIndex = -1;
            const uintptr_t actorStateEntry = ResolveActorStateEntryFromHandle(
                actorStateHandle, &directIndex);
            const uintptr_t controller = EngineRuntime::ActorStateController(actorStateEntry);

            if (controller &&
                controller != localControllerSnapshot &&
                IsReadableObject(controller))
            {
                uintptr_t queue = 0;
                std::uint32_t valueA8 = 0;
                std::uint32_t valueAC = 0;
                std::uint32_t valueB4 = 0;
                ReadControllerFields(controller, queue, valueA8, valueAC, valueB4);

                {
                    std::lock_guard<std::mutex> lock(g_stateMutex);
                    g_lastRemoteController = controller;
                    g_lastRemoteRuntimeObject = runtimeObject;
                    g_lastRemoteActorNetId = actorNetId;
                    g_remoteActorStateEntry = actorStateEntry;
                    g_remoteActorStateComponent = actorStateComponent;
                    g_remoteActorStateHandle = actorStateHandle;
                    g_remoteControllerQueue = queue;
                    g_remoteControllerA8 = valueA8;
                    g_remoteControllerAC = valueAC;
                    g_remoteControllerB4 = valueB4;
                    g_status = "Remote Component-7 motion controller cached";
                }

                g_remoteActorStateIndex.store(directIndex, std::memory_order_release);
                return controller;
            }
        }

        const ULONGLONG now = GetTickCount64();
        if (now - g_lastRemoteControllerLog >= kDiagnosticLogIntervalMs)
        {
            g_lastRemoteControllerLog = now;
            Logger::WriteFormat(
                Logger::Level::Debug,
                "Remote motion controller unavailable: proxyObject=0x%08X c7=0x%08X stateHandle=0x%08X (full scans disabled)",
                static_cast<unsigned int>(runtimeObject),
                static_cast<unsigned int>(actorStateComponent),
                actorStateHandle);
        }

        SetStatus("Remote motion controller unavailable");
        return 0;
    }

    // Resolve resources locally; the queue node takes its own optional references.
    int ResolveResource(unsigned category, std::uint32_t key)
    {
        if (!key) return 0;
        auto* manager = *reinterpret_cast<void**>(RuntimeAddress(
            category == 5 ? 0x019F4D44 : category == 7 ? 0x019F4D4C : 0x019F4D50));
        if (!manager) return -1;
        using Resolve = int(__thiscall*)(void*, std::uint32_t);
        using Lookup = void*(__thiscall*)(void*, int, int);
        const int handle = reinterpret_cast<Resolve>(RuntimeAddress(0x00A70B80))(manager, key);
        if (handle < 2 || !reinterpret_cast<Lookup>(RuntimeAddress(0x00A71E80))(manager, handle, 1)) return -1;
        const auto flags = *reinterpret_cast<std::uint8_t**>(reinterpret_cast<uintptr_t>(manager) + 0x28);
        return (flags[handle] & 0x14) == 4 ? handle : -1;
    }

    bool GuardedReplay(uintptr_t controller, const NetworkManager::MotionEventPacket& packet,
        const NetworkManager::MotionEventPacket* previous, std::uint32_t elapsed = 0, bool worldReplay = false)
    {
        if (!oMotionRequest || !controller || !packet.Animation.RigKey || packet.Animation.Track >= 8) return false;
        __try
        {
            NativeRequest request{};
            request.Owner = *reinterpret_cast<std::uint32_t*>(controller + 0xA8);
            request.ActorHandle = *reinterpret_cast<std::uint32_t*>(controller + 0xB4);
            if (!request.Owner || *reinterpret_cast<int*>(controller + 0xAC) < 2) return false;
            const int rig = ResolveResource(7, packet.Animation.RigKey);
            request.ResourceA = ResolveResource(8, packet.Animation.ResourceKeyA);
            request.ResourceB = ResolveResource(8, packet.Animation.ResourceKeyB);
            if (rig < 2 || request.ResourceA < 0 || request.ResourceB < 0) return false;
            const int currentRig = *reinterpret_cast<int*>(controller + 0xA4);
            if (currentRig >= 2 && currentRig != rig) return false;
            if (currentRig < 2)
            {
                using Bind = void(__thiscall*)(void*, const int*);
                reinterpret_cast<Bind>(RuntimeAddress(0x00CB45F0))(reinterpret_cast<void*>(controller), &rig);
            }
            using Lookup = void*(__thiscall*)(void*, int, int);
            void* manager = *reinterpret_cast<void**>(RuntimeAddress(0x019F4D4C));
            void* rigAsset = reinterpret_cast<Lookup>(RuntimeAddress(0x00A71E80))(manager, rig, 1);
            if (!rigAsset) return false;
            const auto rigAddress = reinterpret_cast<uintptr_t>(rigAsset);
            const int stateCount = *reinterpret_cast<const int*>(rigAddress + 4);
            if (packet.ParameterB < -1 || (packet.ParameterB >= 0 &&
                (stateCount <= packet.ParameterB || stateCount > 65536 ||
                 !*reinterpret_cast<uintptr_t*>(rigAddress + 8)))) return false;
            request.Hash = packet.MotionHash;
            request.StartOffset = packet.Animation.StartOffset;
            request.Flag = packet.FlagA;
            std::memcpy(&request.Speed, &packet.ParameterA, 4);
            request.Blend.Enabled = packet.Animation.BlendEnabled;
            std::memcpy(request.Blend.Values, packet.Animation.Blend, sizeof(request.Blend.Values));
            if (packet.Animation.SelectedVariants)
            {
                std::memcpy(request.Variants, packet.Animation.Variants, 16);
                std::memcpy(request.Weights, packet.Animation.Weights, 16);
            }
            // Resolve the clip against the receiver's model. Never trust a
            // sender's catalog handle/index or copy its callback pointers.
            if (packet.Animation.CatalogKey)
            {
                request.Catalog = ResolveResource(5, packet.Animation.CatalogKey);
                if (request.Catalog < 2) return false;
                // Only borrow catalogs already owned by this receiver's model.
                // Graph active-mask differences must not reject a valid clip,
                // but the queue must not outlive an unowned resource either.
                const int modelHandle = *reinterpret_cast<int*>(request.Owner + 0x198);
                using LookupModel = uintptr_t(__thiscall*)(void*, int);
                auto* modelManager = *reinterpret_cast<void**>(RuntimeAddress(0x019FDF54));
                const auto model = reinterpret_cast<LookupModel>(RuntimeAddress(0x00A6DF80))(modelManager, modelHandle);
                if (!model) return false;
                bool owned = *reinterpret_cast<int*>(request.Owner + 0x1B4) == request.Catalog;
                const int catalogCount = *reinterpret_cast<int*>(model + 0x190);
                const auto catalogs = *reinterpret_cast<const int**>(model + 0x18C);
                if (catalogCount < 0 || catalogCount > 4096 || (catalogCount && !catalogs)) return false;
                for (int i = 0; !owned && i < catalogCount; ++i) owned = catalogs[i] == request.Catalog;
                if (!owned) return false;
                auto* assets = *reinterpret_cast<void**>(RuntimeAddress(0x019F4D44));
                const auto catalog = reinterpret_cast<uintptr_t>(reinterpret_cast<Lookup>(RuntimeAddress(0x00A71E80))(assets, request.Catalog, 1));
                if (!catalog) return false;
                const int namesCount = *reinterpret_cast<int*>(catalog + 4);
                const auto names = *reinterpret_cast<const std::uint32_t**>(catalog + 8);
                const int entryCount = *reinterpret_cast<int*>(catalog + 0x10);
                const auto entries = *reinterpret_cast<uintptr_t*>(catalog + 0x14);
                if (!names || !entries || namesCount <= 0 || namesCount > 65536 || entryCount < namesCount) return false;
                for (int i = 0; i < namesCount; ++i)
                    if (names[i] == request.Hash) { request.CatalogIndex = i; break; }
                if (request.CatalogIndex < 0) return false;
                const int variants = *reinterpret_cast<int*>(entries + request.CatalogIndex * 16);
                if (variants <= 0 || variants > 65536) return false;
                for (int variant : request.Variants) if (variant < -1 || variant >= variants) return false;
            }
            else
            {
                using ResolveClip = bool(__thiscall*)(void*, NativeRequest*);
                if (!reinterpret_cast<ResolveClip>(RuntimeAddress(0x00CE71D0))(rigAsset, &request)) return false;
            }
            // A queued clip alone is insufficient: D464D6 skips D44790 when
            // the owner's catalog activation counts are all zero. Visual-only
            // loading does not restore these transient counts. Use the native
            // activation function so its resource-cache bookkeeping is balanced.
            {
                using LookupModel = uintptr_t(__thiscall*)(void*, int);
                auto* modelManager = *reinterpret_cast<void**>(RuntimeAddress(0x019FDF54));
                const int modelHandle = *reinterpret_cast<int*>(request.Owner + 0x198);
                const auto model = reinterpret_cast<LookupModel>(RuntimeAddress(0x00A6DF80))(modelManager, modelHandle);
                if (!model) return false;
                const int count = *reinterpret_cast<int*>(model + 0x190);
                const auto catalogs = *reinterpret_cast<const int**>(model + 0x18C);
                const int activeCount = *reinterpret_cast<int*>(request.Owner + 0x1A8);
                const auto active = *reinterpret_cast<const std::uint8_t**>(request.Owner + 0x1A4);
                if (count <= 0 || count > 4096 || activeCount < count || !catalogs || !active) return false;
                int index = -1;
                for (int i = 0; i < count; ++i)
                    if (catalogs[i] == request.Catalog) { index = i; break; }
                if (index < 0) return false;
                if (!active[index])
                {
                    using ActivateCatalog = void(__thiscall*)(void*, const int*, bool);
                    reinterpret_cast<ActivateCatalog>(RuntimeAddress(0x00CCB840))(
                        reinterpret_cast<void*>(request.Owner), &request.Catalog, false);
                    if (!active[index]) return false;
                    Logger::WriteFormat(Logger::Level::Debug,
                        "Remote animation catalog activated actor=%u catalog=0x%08X slot=%d",
                        packet.ActorNetId, packet.Animation.CatalogKey, index);
                }
            }
            int count = *reinterpret_cast<int*>(controller + 0x64);
            if (count < 0 || count > 64) return false;
            while (count <= packet.Animation.Track)
            {
                using CreateTrack = void(__thiscall*)(void*, int);
                reinterpret_cast<CreateTrack>(RuntimeAddress(0x00D3EBF0))(reinterpret_cast<void*>(controller), count);
                const int next = *reinterpret_cast<int*>(controller + 0x64);
                if (next <= count || next > 64) return false;
                count = next;
            }
            const auto tracks = *reinterpret_cast<uintptr_t*>(controller + 0x60);
            if (!tracks) return false;
            // Mirror D3ECC5/D3ECD1 and D1D856/D1D862. D32260 sets
            // these controller summary flags at initialization; bypassing the
            // normal request wrapper must also perform its flag transition.
            *reinterpret_cast<std::uint16_t*>(controller + 0xB8) &= static_cast<std::uint16_t>(~0x18u);
            const auto queue = tracks + packet.Animation.Track * 0x5C + 4;
            // D405C0 consumes the queue into controller+14's active clip list.
            // Updating only queued nodes restarts already-playing blend clips.
            // D0F380 maps catalog/index/variant to +34/+60/+64, group to +5C,
            // speed to +74 and variant weight to +78. Only reuse the complete
            // current group after an unchanged request identity; never seek it.
            if (!packet.Animation.PlaybackStarted && previous && previous->MotionHash == packet.MotionHash &&
                previous->ParameterB == packet.ParameterB && previous->FlagA == packet.FlagA &&
                previous->Animation.RigKey == packet.Animation.RigKey &&
                previous->Animation.ResourceKeyA == packet.Animation.ResourceKeyA &&
                previous->Animation.ResourceKeyB == packet.Animation.ResourceKeyB &&
                previous->Animation.CatalogKey == packet.Animation.CatalogKey &&
                previous->Animation.StartOffset == packet.Animation.StartOffset &&
                previous->Animation.SelectedVariants && packet.Animation.SelectedVariants &&
                previous->Animation.BlendEnabled == packet.Animation.BlendEnabled &&
                !std::memcmp(previous->Animation.Blend, packet.Animation.Blend, sizeof(packet.Animation.Blend)) &&
                !std::memcmp(previous->Animation.Variants, packet.Animation.Variants, sizeof(packet.Animation.Variants)) &&
                *reinterpret_cast<int*>(queue + 0x1C) == 0)
            {
                const auto track = queue - 4;
                const int groups = *reinterpret_cast<int*>(track + 0x3C);
                const auto groupIds = *reinterpret_cast<const int**>(track + 0x38);
                const int activeCount = *reinterpret_cast<int*>(controller + 0x2C);
                const auto activeClips = *reinterpret_cast<const uintptr_t**>(controller + 0x28);
                if (groups > 0 && groups <= 4096 && groupIds && activeCount > 0 && activeCount <= 4096 && activeClips)
                {
                    const int group = groupIds[groups - 1];
                    uintptr_t matches[4]{};
                    bool complete = group >= 0;
                    unsigned expected = 0, found = 0;
                    for (int variant : request.Variants) if (variant >= 0) ++expected;
                    for (int i = 0; complete && i < activeCount; ++i)
                    {
                        const auto clip = activeClips[i];
                        if (!clip || *reinterpret_cast<int*>(clip + 0x5C) != group) continue;
                        int slot = -1;
                        for (int v = 0; v < 4; ++v)
                            if (request.Variants[v] >= 0 && request.Variants[v] == *reinterpret_cast<int*>(clip + 0x64)) { slot = v; break; }
                        if (slot < 0 || matches[slot] || (*reinterpret_cast<unsigned short*>(clip + 0x80) & 2) ||
                            *reinterpret_cast<int*>(clip + 0x34) != request.Catalog ||
                            *reinterpret_cast<int*>(clip + 0x60) != request.CatalogIndex ||
                            *reinterpret_cast<int*>(clip + 0x38) != request.ResourceA ||
                            *reinterpret_cast<int*>(clip + 0x3C) != request.ResourceB) { complete = false; break; }
                        matches[slot] = clip; ++found;
                    }
                    if (complete && expected && found == expected)
                    {
                        for (int v = 0; v < 4; ++v) if (matches[v])
                        {
                            *reinterpret_cast<float*>(matches[v] + 0x74) = request.Speed;
                            *reinterpret_cast<float*>(matches[v] + 0x78) = request.Weights[v];
                        }
                        return true;
                    }
                }
            }
            // Blend weights/speed can change each frame without changing the
            // clip. Update the sole current queue node in place so its playback
            // clock survives. Only reuse an exact catalog/variant/resource match.
            const int queued = *reinterpret_cast<int*>(queue + 0x1C);
            const int capacity = *reinterpret_cast<int*>(queue + 8);
            const int read = *reinterpret_cast<int*>(queue + 0x14);
            const auto slots = *reinterpret_cast<uintptr_t*>(queue + 4);
            if (!worldReplay && !packet.Animation.PlaybackStarted && queued == 1 && slots && capacity > 0 && capacity <= 4096 && read >= 0 && read < capacity)
            {
                const auto node = *reinterpret_cast<uintptr_t*>(slots + read * 4);
                if (node && *reinterpret_cast<int*>(node + 0x38) == packet.ParameterB &&
                    *reinterpret_cast<int*>(node + 4) == request.CatalogIndex &&
                    *reinterpret_cast<int*>(node + 0x2C) == request.Catalog &&
                    *reinterpret_cast<int*>(node + 0x30) == request.ResourceA &&
                    *reinterpret_cast<int*>(node + 0x34) == request.ResourceB &&
                    *reinterpret_cast<std::uint32_t*>(node + 0x40) == request.StartOffset &&
                    *reinterpret_cast<std::uint8_t*>(node + 0x68) == request.Flag &&
                    !std::memcmp(reinterpret_cast<void*>(node + 8), request.Variants, 16))
                {
                    std::memcpy(reinterpret_cast<void*>(node + 0x18), request.Weights, 16);
                    std::memcpy(reinterpret_cast<void*>(node + 0x28), &request.Speed, 4);
                    std::memcpy(reinterpret_cast<void*>(node + 0x44), &request.Blend, sizeof(request.Blend));
                    return true;
                }
            }
            using Clear = void(__thiscall*)(void*);
            reinterpret_cast<Clear>(RuntimeAddress(0x00CE6910))(reinterpret_cast<void*>(queue));
            // D1D5D0 retains its own optional resource references. Our stack
            // descriptor borrows handles and must not retain/release them again.
            oMotionRequest(rigAsset, &request, packet.ParameterB, -1, reinterpret_cast<void*>(queue), nullptr);
            *reinterpret_cast<std::uint8_t*>(queue + 0x20) |= 1;
            if (packet.Animation.PlaybackStarted || !previous || worldReplay)
            {
                // The sender has already passed its graph transition gate.
                // D42A50 is the native consume-if-queued wrapper (RET 0Ch).
                // Rechecking CD12D0 here can strand locomotion behind idle,
                // since sender-local transition scratch is deliberately absent.
                using Start = int(__thiscall*)(void*, int, unsigned, std::uint32_t*);
                reinterpret_cast<Start>(RuntimeAddress(0x00D42A50))(
                    reinterpret_cast<void*>(controller), packet.Animation.Track, 0u - elapsed, nullptr);
                // Consumption can grow/reallocate the native track array.
                const auto currentTracks = *reinterpret_cast<uintptr_t*>(controller + 0x60);
                const int currentCount = *reinterpret_cast<int*>(controller + 0x64);
                return currentTracks && currentCount > packet.Animation.Track && currentCount <= 64 &&
                    *reinterpret_cast<int*>(currentTracks + packet.Animation.Track * 0x5C + 0x20) == 0;
            }
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

#ifdef AMALUR_TEST_HOOKS
    std::string LayerText(uintptr_t controller)
    {
        std::string text;
        const auto word = [](uintptr_t address) { int value = 0; return address && SafeRead(address, value) ? value : 0; };
        const auto tracks = static_cast<uintptr_t>(word(controller + 0x60)), clips = static_cast<uintptr_t>(word(controller + 0x28));
        const int count = word(controller + 0x64), clipCount = word(controller + 0x2C);
        for (int t = 0; t < count && t < 8; ++t)
        {
            const auto track = tracks + t * 0x5C;
            text += "[" + std::to_string(t) + " q" + std::to_string(word(track + 0x20));
            for (int g = 0; g < word(track + 0x3C) && g < 6; ++g)
            {
                const int group = word(static_cast<uintptr_t>(word(track + 0x38)) + g * 4);
                text += " " + std::to_string(group) + ":";
                for (int i = 0; i < clipCount && i < 64; ++i)
                {
                    const auto clip = static_cast<uintptr_t>(word(clips + i * 4));
                    if (word(clip + 0x5C) == group) text += std::to_string(word(clip + 0x60)) + "/" + std::to_string(word(clip + 0x80) & 0xFFFF) + ",";
                }
            }
            text += "]";
        }
        return text;
    }
#endif

    // A visual-tree reload or a finished one-shot can leave no live clips.
    // Recover only an empty/finished controller, never interrupt live playback.
    bool BuildIdleRecovery(uintptr_t controller, NetworkManager::MotionEventPacket* idle)
    {
        __try
        {
            const int clips = *reinterpret_cast<int*>(controller + 0x2C);
            const auto active = *reinterpret_cast<const uintptr_t**>(controller + 0x28);
            const int tracks = *reinterpret_cast<int*>(controller + 0x64);
            const auto trackData = *reinterpret_cast<uintptr_t*>(controller + 0x60);
            if (clips < 0 || clips > 4096 || (clips && !active) || tracks < 0 || tracks > 64 || (tracks && !trackData)) return false;
            for (int i = 0; i < clips; ++i)
                if (!active[i] || !(*reinterpret_cast<unsigned short*>(active[i] + 0x80) & 2)) return false;
            for (int i = 0; i < tracks; ++i)
                if (*reinterpret_cast<int*>(trackData + i * 0x5C + 0x20) != 0) return false;
            NativeBlend blend{};
            if (!CaptureRequestValues(reinterpret_cast<void*>(controller), 0, 0, &blend, &idle->Animation)) return false;
            idle->MotionHash = *reinterpret_cast<unsigned*>(controller + 0xB0);
            if (!idle->MotionHash) return false;
            idle->RequestedVariant = -1;
            const float speed = 1;
            std::memcpy(&idle->ParameterA, &speed, 4);
            // Local recovery only; CE71D0 resolves the receiver's default clip.
            idle->Animation.PlaybackStarted = 1;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    // True when nothing unfinished remains in the track's current clip group.
    bool TrackIdle(uintptr_t controller, unsigned track, int* currentGroup = nullptr)
    {
        __try
        {
            const int trackCount = *reinterpret_cast<int*>(controller + 0x64);
            const auto tracks = *reinterpret_cast<uintptr_t*>(controller + 0x60);
            if (trackCount < 0 || trackCount > 64 || (trackCount && !tracks)) return false;
            if (static_cast<int>(track) >= trackCount) return true;
            const auto entry = tracks + track * 0x5C;
            if (*reinterpret_cast<int*>(entry + 0x20) != 0) return false; // still queued
            const int groupCount = *reinterpret_cast<int*>(entry + 0x3C);
            const auto groups = *reinterpret_cast<const int**>(entry + 0x38);
            if (!groupCount) return true;
            if (groupCount < 0 || groupCount > 4096 || !groups) return false;
            const int group = groups[groupCount - 1];
            const int count = *reinterpret_cast<int*>(controller + 0x2C);
            const auto clips = *reinterpret_cast<const uintptr_t**>(controller + 0x28);
            if (count < 0 || count > 4096 || (count && !clips)) return false;
            for (int i = 0; i < count; ++i)
                if (clips[i] && *reinterpret_cast<int*>(clips[i] + 0x5C) == group &&
                    !(*reinterpret_cast<unsigned short*>(clips[i] + 0x80) & 2))
                { if (currentGroup) *currentGroup = group; return false; }
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    // End an overlay layer that finished on the sender. Track 0 is the base
    // pose and is only ever replaced, never removed.
    bool StopTrack(uintptr_t controller, unsigned track)
    {
        if (!controller || !track || track >= 8) return false;
        int group = -1;
        if (TrackIdle(controller, track, &group)) return true;
        if (group < 0) return false;
        // D24C80(actorState, group, finish) RET 8: builds the native blend
        // context, ends the group's clips and unlinks it from its track.
        // actorState owns the embedded controller at +44.
        const auto owner = controller - 0x44;
        const auto target = RuntimeAddress(0x00D24C80);
        const unsigned char head[]{0x83,0xEC,0x54,0xA1}, tail[]{0x33,0xC4,0x89,0x44,0x24,0x50}; // cookie operand relocates
        unsigned char actual[14]{};
        std::uint32_t recordedOwner = 0;
        if (!SafeRead(controller + 0xA8, recordedOwner) || recordedOwner != owner ||
            !EngineRuntime::ReadBytes(target, actual, sizeof(actual)) ||
            std::memcmp(actual, head, sizeof(head)) || std::memcmp(actual + 8, tail, sizeof(tail))) return false;
        __try
        {
            using Stop = void(__thiscall*)(void*, int, int);
            reinterpret_cast<Stop>(target)(reinterpret_cast<void*>(owner), group, 1);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    // Sample live weights/speed instead of assuming the onset request remains
    // the graph's current blend. All reads stay on the frame thread.
    bool RefreshPlayingState(uintptr_t controller, NetworkManager::MotionEventPacket* packet)
    {
        __try
        {
            if (!controller || !packet->Animation.SelectedVariants) return false;
            const int trackCount = *reinterpret_cast<int*>(controller + 0x64);
            const auto tracks = *reinterpret_cast<uintptr_t*>(controller + 0x60);
            if (!tracks || trackCount <= packet->Animation.Track || trackCount > 64) return false;
            const auto track = tracks + packet->Animation.Track * 0x5C;
            const int groupCount = *reinterpret_cast<int*>(track + 0x3C);
            const auto groups = *reinterpret_cast<const int**>(track + 0x38);
            if (!groups || groupCount <= 0 || groupCount > 4096) return false;
            const int group = groups[groupCount - 1];
            if (group < 0) return false;
            const int count = *reinterpret_cast<int*>(controller + 0x2C);
            const auto clips = *reinterpret_cast<const uintptr_t**>(controller + 0x28);
            if (!clips || count <= 0 || count > 4096) return false;
            bool found[4]{};
            unsigned matched = 0, expected = 0;
            for (int variant : packet->Animation.Variants) if (variant >= 0) ++expected;
            for (int i = 0; i < count; ++i)
            {
                const auto clip = clips[i];
                if (!clip || *reinterpret_cast<int*>(clip + 0x5C) != group ||
                    (*reinterpret_cast<unsigned short*>(clip + 0x80) & 2)) continue;
                const int catalogHandle = *reinterpret_cast<int*>(clip + 0x34);
                if (ResourceKey(catalogHandle, 5) != packet->Animation.CatalogKey ||
                    ResourceKey(*reinterpret_cast<int*>(clip + 0x38), 8) != packet->Animation.ResourceKeyA ||
                    ResourceKey(*reinterpret_cast<int*>(clip + 0x3C), 8) != packet->Animation.ResourceKeyB) return false;
                using Lookup = uintptr_t(__thiscall*)(void*, int, int);
                auto* manager = *reinterpret_cast<void**>(RuntimeAddress(0x019F4D44));
                const auto catalog = reinterpret_cast<Lookup>(RuntimeAddress(0x00A71E80))(manager, catalogHandle, 1);
                if (!catalog) return false;
                const int index = *reinterpret_cast<int*>(clip + 0x60);
                const int namesCount = *reinterpret_cast<int*>(catalog + 4);
                const auto names = *reinterpret_cast<const std::uint32_t**>(catalog + 8);
                if (!names || index < 0 || index >= namesCount || namesCount > 65536 || names[index] != packet->MotionHash) return false;
                const int variant = *reinterpret_cast<int*>(clip + 0x64);
                int slot = -1;
                for (int v = 0; v < 4; ++v) if (packet->Animation.Variants[v] == variant) { slot = v; break; }
                if (slot < 0 || found[slot]) return false;
                found[slot] = true; ++matched;
                const float speed = *reinterpret_cast<float*>(clip + 0x74);
                packet->Animation.Weights[slot] = *reinterpret_cast<float*>(clip + 0x78);
                std::memcpy(&packet->ParameterA, &speed, sizeof(speed));
            }
            if (!expected || matched != expected) return false;
            packet->Animation.PlaybackStarted = 0;
            AmalurNet::Packet check{};
            check.MotionHash = packet->MotionHash; check.RequestedVariant = packet->RequestedVariant;
            check.ParameterA = packet->ParameterA; check.ParameterB = packet->ParameterB; check.FlagA = packet->FlagA;
            std::memcpy(check.VisualData, &packet->Animation, sizeof(packet->Animation));
            return AmalurNet::ValidAnimation(check);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    enum class WorldCaptureStage : unsigned
    { Controller, Layout, Groups, Variants, Resources, Catalog, MixedGroup, Validation, Empty, Exception, Count };

    bool CaptureWorldTrack(uintptr_t controller, uintptr_t tracks, int trackIndex, const uintptr_t* clips,
        int clipCount, AmalurNet::WorldMotionTrack& sample, WorldCaptureStage* stage)
    {
        __try
        {
            *stage = WorldCaptureStage::Empty;
            const auto track = tracks + trackIndex * 0x5C;
            const int groupsCount = *reinterpret_cast<int*>(track + 0x3C);
            const auto groups = *reinterpret_cast<const int**>(track + 0x38);
            if (!groupsCount) return false;
            *stage = WorldCaptureStage::Groups;
            if (!groups || groupsCount < 0 || groupsCount > 4096) return false;
            const int group = groups[groupsCount - 1];
            if (group < 0) return false;
            for (float& weight : sample.Animation.Weights) weight = 0;
            unsigned variants = 0;
            int catalogHandle = 0, catalogIndex = -1, resourceA = 0, resourceB = 0;
            for (int i = 0; i < clipCount; ++i)
            {
                const auto clip = clips[i];
                if (!clip || *reinterpret_cast<int*>(clip + 0x5C) != group ||
                    (*reinterpret_cast<unsigned short*>(clip + 0x80) & 2)) continue;
                const int variant = *reinterpret_cast<int*>(clip + 0x64);
                *stage = WorldCaptureStage::Variants;
                if (variant < 0 || variant > 65535 || variants == 4) return false;
                if (!variants)
                {
                    catalogHandle = *reinterpret_cast<int*>(clip + 0x34);
                    catalogIndex = *reinterpret_cast<int*>(clip + 0x60);
                    resourceA = *reinterpret_cast<int*>(clip + 0x38);
                    resourceB = *reinterpret_cast<int*>(clip + 0x3C);
                    NativeBlend blend{};
                    *stage = WorldCaptureStage::Resources;
                    if (!CaptureRequestValues(reinterpret_cast<void*>(controller), resourceA, resourceB, &blend, &sample.Animation)) return false;
                    *stage = WorldCaptureStage::Catalog;
                    sample.Animation.CatalogKey = ResourceKey(catalogHandle, 5);
                    if (!sample.Animation.CatalogKey) return false;
                    using Lookup = uintptr_t(__thiscall*)(void*, int, int);
                    auto* manager = *reinterpret_cast<void**>(RuntimeAddress(0x019F4D44));
                    const auto catalog = reinterpret_cast<Lookup>(RuntimeAddress(0x00A71E80))(manager, catalogHandle, 1);
                    if (!catalog) return false;
                    const int count = *reinterpret_cast<int*>(catalog + 4);
                    const auto names = *reinterpret_cast<const std::uint32_t**>(catalog + 8);
                    if (!names || catalogIndex < 0 || catalogIndex >= count || count > 65536) return false;
                    sample.Hash = names[catalogIndex];
                    sample.SpeedBits = *reinterpret_cast<int*>(clip + 0x74);
                    // +48 is the native start clock, not a process pointer.
                    sample.Onset = *reinterpret_cast<std::uint32_t*>(clip + 0x48);
                    sample.Group = static_cast<std::uint32_t>(group);
                    sample.Elapsed = *reinterpret_cast<std::uint32_t*>(controller + 0x24) - sample.Onset;
                    sample.Animation.StartOffset = *reinterpret_cast<std::uint32_t*>(clip + 0x50);
                    sample.Animation.Track = static_cast<std::uint8_t>(trackIndex);
                    sample.Animation.SelectedVariants = 1;
                }
                else if (*reinterpret_cast<int*>(clip + 0x34) != catalogHandle ||
                    *reinterpret_cast<int*>(clip + 0x60) != catalogIndex ||
                    *reinterpret_cast<int*>(clip + 0x38) != resourceA ||
                    *reinterpret_cast<int*>(clip + 0x3C) != resourceB ||
                    *reinterpret_cast<int*>(clip + 0x74) != sample.SpeedBits)
                { *stage = WorldCaptureStage::MixedGroup; return false; }
                for (unsigned v = 0; v < variants; ++v)
                    if (sample.Animation.Variants[v] == variant) return false;
                sample.Animation.Variants[variants] = variant;
                sample.Animation.Weights[variants++] = *reinterpret_cast<float*>(clip + 0x78);
            }
            if (!variants) return false;
            AmalurNet::CanonicalizeWorldVariants(sample);
            AmalurNet::Packet check{};
            check.MotionHash = sample.Hash;
            check.ParameterA = sample.SpeedBits;
            check.ParameterB = -1;
            check.RequestedVariant = sample.Animation.Variants[0];
            std::memcpy(check.VisualData, &sample.Animation, sizeof(sample.Animation));
            *stage = WorldCaptureStage::Validation;
            return sample.Elapsed <= 0x7FFFFFFFu && AmalurNet::ValidAnimation(check);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { *stage = WorldCaptureStage::Exception; return false; }
    }

    bool CaptureWorldTracks(uintptr_t controller, AmalurNet::WorldMotionState* state, WorldCaptureStage* stage)
    {
        __try
        {
            *stage = WorldCaptureStage::Layout;
            const auto tracks = *reinterpret_cast<uintptr_t*>(controller + 0x60);
            const int trackCount = *reinterpret_cast<int*>(controller + 0x64);
            const auto clips = *reinterpret_cast<const uintptr_t**>(controller + 0x28);
            const int clipCount = *reinterpret_cast<int*>(controller + 0x2C);
            if (trackCount == 0 || clipCount == 0) { *stage = WorldCaptureStage::Empty; return false; }
            if (!tracks || trackCount < 1 || trackCount > 64 || !clips || clipCount < 1 || clipCount > 512) return false;
            for (int t = 0; t < (std::min)(trackCount, 8); ++t)
            {
                AmalurNet::WorldMotionTrack sample{};
                if (CaptureWorldTrack(controller, tracks, t, clips, clipCount, sample, stage))
                    state->Tracks[state->Count++] = sample;
            }
            AmalurNet::Packet check{};
            check.VisualBytes = sizeof(*state);
            std::memcpy(check.VisualData, state, sizeof(*state));
            *stage = state->Count ? WorldCaptureStage::Validation : WorldCaptureStage::Empty;
            return state->Count && AmalurNet::ValidWorldMotion(check);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { *stage = WorldCaptureStage::Exception; return false; }
    }

    NetworkManager::MotionEventPacket WorldEvent(const AmalurNet::WorldMotionTrack& track)
    {
        NetworkManager::MotionEventPacket packet{};
        packet.MotionHash = track.Hash; packet.ParameterA = track.SpeedBits;
        packet.ParameterB = -1; packet.RequestedVariant = track.Animation.Variants[0];
        packet.Animation = track.Animation;
        return packet;
    }

    // Clips that were already playing when the controller was adopted (a drawn
    // weapon stance, for example) never pass through hConsumeMotion again.
    // Publish what is really playing whenever it differs from what was sent.
    void ReconcilePlayingLayers(uintptr_t controller)
    {
        struct Seen { std::uint32_t Hash = 0, Group = 0, Sequence = 0; unsigned Samples = 0; };
        static std::array<Seen, 8> seen{};
        static ULONGLONG next = 0;
        const auto now = GetTickCount64();
        if (!controller || now < next) return;
        next = now + 100;
        AmalurNet::WorldMotionState live{};
        WorldCaptureStage stage{};
        if (!CaptureWorldTracks(controller, &live, &stage)) return;
        std::array<NetworkManager::MotionEventPacket, 8> latest{};
        { std::lock_guard<std::mutex> lock(g_outgoingMutex); latest = g_latestMotion; }
        const auto space = EngineRuntime::GetActorSpaceKey(PositionTracker::GetObjectHandle());
        if (!space) return;
        for (unsigned i = 0; i < live.Count; ++i)
        {
            const auto& track = live.Tracks[i];
            const auto index = track.Animation.Track;
            if (index >= latest.size()) continue;
            const auto& known = latest[index];
            auto& candidate = seen[index];
            if (known.MotionHash == track.Hash && !known.Animation.Stopped && known.Animation.SelectedVariants &&
                known.SpaceKey == space && known.Animation.CatalogKey == track.Animation.CatalogKey) { candidate = {}; continue; }
            // Three equal samples: a normal transition reports itself first.
            if (candidate.Hash != track.Hash || candidate.Group != track.Group || candidate.Sequence != known.PacketSequence)
                candidate = {track.Hash, track.Group, known.PacketSequence, 0};
            if (++candidate.Samples < 3) continue;
            auto packet = WorldEvent(track);
            packet.Animation.PlaybackStarted = 1;
            packet.ActorNetId = g_localPlayerIdFast.load(std::memory_order_acquire);
            packet.PacketSequence = ++g_packetSequence;
            packet.SenderTick = GetTickCount();
            packet.SpaceKey = space;
            TryQueueOutgoingMotion(packet, &known.PacketSequence);
            candidate = {};
        }
    }

    void FlushOutgoingMotion()
    {
        if (!g_canSendMotionFast.load(std::memory_order_acquire)) return;
        const auto controller = g_localControllerFast.load(std::memory_order_acquire);
        static ULONGLONG nextBlendCapture = 0;
        if (GetTickCount64() >= nextBlendCapture)
        {
            nextBlendCapture = GetTickCount64() + 50;
            std::array<NetworkManager::MotionEventPacket, 8> states{};
            { std::lock_guard<std::mutex> lock(g_outgoingMutex); states = g_latestMotion; }
            const auto space = EngineRuntime::GetActorSpaceKey(PositionTracker::GetObjectHandle());
            static std::array<std::uint32_t, 8> idleSequence{};
            for (auto state : states)
            {
                if (!space || state.SpaceKey != space || !state.MotionHash || state.Animation.Stopped) continue;
                const auto capturedSequence = state.PacketSequence;
                auto& idle = idleSequence[state.Animation.Track];
                if (state.Animation.Track && controller && TrackIdle(controller, state.Animation.Track))
                {
                    // Two samples in a row: a layer handing over to its next
                    // clip can be momentarily empty.
                    if (idle != capturedSequence) { idle = capturedSequence; continue; }
                    state.Animation.Stopped = 1; state.Animation.PlaybackStarted = 0;
                    state.SenderTick = GetTickCount();
                    state.PacketSequence = ++g_packetSequence;
                    TryQueueOutgoingMotion(state, &capturedSequence);
                    continue;
                }
                idle = 0;
                if (RefreshPlayingState(controller, &state))
                {
                    state.SenderTick = GetTickCount();
                    state.PacketSequence = ++g_packetSequence;
                    TryQueueOutgoingMotion(state, &capturedSequence);
                }
            }
        }
        ReconcilePlayingLayers(controller);
        bool sent = false;
        for (int processed = 0; processed < kMaxOutgoingMotionPerPump; ++processed)
        {
            NetworkManager::MotionEventPacket packet{};
            if (!TryPopOutgoingMotion(packet)) break;
            if (GetTickCount() - packet.SenderTick > 750) continue;
            if (NetworkManager::SendMotionEvent(packet)) { ++g_sentPackets; sent = true; }
            else
            {
                // Network worker is busy: retry this event next frame instead
                // of blocking Present or losing a short attack transition.
                std::lock_guard<std::mutex> lock(g_outgoingMutex);
                if (g_outgoingCount < kMaxQueuedOutgoingMotion)
                {
                    g_outgoingReadIndex = (g_outgoingReadIndex + kMaxQueuedOutgoingMotion - 1) % kMaxQueuedOutgoingMotion;
                    g_outgoingMotion[g_outgoingReadIndex] = packet; ++g_outgoingCount;
                }
                else ++g_droppedPackets;
                break;
            }
        }
        const auto now = GetTickCount64();
        if (sent) g_nextStateResend = now + 1000;
        if (now < g_nextStateResend) return;
        g_nextStateResend = now + 1000;
        std::array<NetworkManager::MotionEventPacket, 8> latest{};
        {
            std::lock_guard<std::mutex> lock(g_outgoingMutex);
            latest = g_latestMotion;
        }
        for (const auto& state : latest)
            if (state.MotionHash && !state.Animation.Stopped)
            {
                auto current = state;
                if (RefreshPlayingState(controller, &current))
                {
                    // This is a fresh live sample, not a transport retry. Send
                    // its refreshed weights/speed with a new state serial so
                    // the receiver does not discard it as an old onset.
                    current.SenderTick = GetTickCount();
                    current.PacketSequence = ++g_packetSequence;
                    // A native onset may have arrived during capture. Use the
                    // same generation check as the 50 ms refresh so a stale
                    // baseline cannot overtake a newly queued attack.
                    TryQueueOutgoingMotion(current, &state.PacketSequence);
                }
            }
    }

}

namespace MotionReplication
{
    void SetFriendBodies(const std::uint32_t* handles, std::size_t count)
    {
        for (std::size_t i = 0; i < std::size(g_friends); ++i)
            g_friends[i].store(i < count ? handles[i] : 0, std::memory_order_release);
    }

    void PlaceLocalPlayer(float x, float y, float z)
    {
        std::lock_guard<std::mutex> lock(g_placeMutex);
        g_place[0] = x; g_place[1] = y; g_place[2] = z; g_place[3] = 1.0f;
        g_placePending.store(true, std::memory_order_release);
    }

    std::uint32_t WorldRigKey(uintptr_t object)
    {
        const auto controller = WorldController(object);
        int rig = 0;
        if (!controller || !SafeRead(controller + 0xA4, rig)) return 0;
        __try { return ResourceKey(rig, 7); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    }

    bool HasWorldController(uintptr_t object)
    {
        return WorldController(object) != 0;
    }

    bool CaptureWorldActor(uintptr_t object, AmalurNet::WorldMotionState& state)
    {
        state = {};
        const auto controller = WorldController(object);
        auto stage = WorldCaptureStage::Controller;
        const bool captured = controller && CaptureWorldTracks(controller, &state, &stage);
        // Frame-thread aggregate diagnostics: distinguish static scenery with
        // no clips from a broken controller/resource mapping, without per-NPC spam.
        static unsigned succeeded = 0, failed[static_cast<unsigned>(WorldCaptureStage::Count)]{};
        static ULONGLONG nextReport = 0;
        if (captured) ++succeeded;
        else { ++failed[static_cast<unsigned>(stage)]; state = {}; }
        const auto now = GetTickCount64();
        if (now >= nextReport)
        {
            Logger::WriteFormat(Logger::Level::Debug,
                "World capture ok=%u controller=%u layout=%u groups=%u variants=%u resources=%u catalog=%u mixed=%u validation=%u empty=%u exceptions=%u",
                succeeded, failed[0], failed[1], failed[2], failed[3], failed[4], failed[5], failed[6], failed[7], failed[8], failed[9]);
            nextReport = now + 5000;
        }
        return captured;
    }

    void ClearWorldActors()
    {
        g_worldPlayback.clear();
        g_worldRetryAfter.clear();
        std::lock_guard<std::mutex> lock(g_authorityMutex);
        g_authority.clear();
    }

    void ReleaseWorldActor(std::uint32_t handle)
    {
        for (auto it = g_worldPlayback.begin(); it != g_worldPlayback.end();)
            if (it->second.Handle == handle)
            { DropAuthority(it->first); g_worldRetryAfter.erase(it->first); it = g_worldPlayback.erase(it); }
            else ++it;
    }

    bool ApplyWorldActor(uintptr_t object, std::uint32_t handle, std::uint32_t space,
        const AmalurNet::WorldMotionState& state, std::uint64_t receivedAt)
    {
        g_worldThread.store(GetCurrentThreadId());
        const auto now = GetTickCount64();
        for (auto it = g_worldPlayback.begin(); it != g_worldPlayback.end();)
            if (now - it->second.Received > 1500) { DropAuthority(it->first); it = g_worldPlayback.erase(it); } else ++it;
        for (auto it = g_worldRetryAfter.begin(); it != g_worldRetryAfter.end();)
            if (it->second <= now) it = g_worldRetryAfter.erase(it); else ++it;
        const auto controller = WorldController(object);
        if (!controller) return false;
        if (!g_behaviorTarget || !g_hookInstalled.load() || NetworkManager::GetMode() != NetworkManager::Mode::Client ||
            !state.Count || state.Count > 8 || now - receivedAt > 1500 || handle == PositionTracker::GetObjectHandle())
        { DropAuthority(controller); g_worldPlayback.erase(controller); return false; }
        AmalurNet::Packet check{};
        check.VisualBytes = sizeof(state); std::memcpy(check.VisualData, &state, sizeof(state));
        if (!AmalurNet::ValidWorldMotion(check)) { DropAuthority(controller); g_worldPlayback.erase(controller); return false; }
        if (g_worldRetryAfter.count(controller)) return false;
        const auto old = g_worldPlayback.find(controller);
        const bool same = old != g_worldPlayback.end() && old->second.Object == object && old->second.Handle == handle && old->second.Space == space;
        if (same && old->second.Received == receivedAt && !std::memcmp(&old->second.State, &state, sizeof(state))) return true;
        bool success = true;
        const bool wasApplying = g_applyingRemoteMotion;
        g_applyingRemoteMotion = true;
        for (unsigned i = 0; i < state.Count; ++i)
        {
            const auto& track = state.Tracks[i];
            const AmalurNet::WorldMotionTrack* previous = nullptr;
            if (same) for (unsigned j = 0; j < old->second.State.Count; ++j)
                if (old->second.State.Tracks[j].Animation.Track == track.Animation.Track) previous = &old->second.State.Tracks[j];
            auto packet = WorldEvent(track);
            auto prior = previous ? WorldEvent(*previous) : NetworkManager::MotionEventPacket{};
            packet.Animation.PlaybackStarted = !previous || previous->Onset != track.Onset ||
                previous->Group != track.Group || previous->Hash != track.Hash ||
                previous->Animation.CatalogKey != track.Animation.CatalogKey ||
                previous->Animation.ResourceKeyA != track.Animation.ResourceKeyA ||
                previous->Animation.ResourceKeyB != track.Animation.ResourceKeyB ||
                previous->Animation.StartOffset != track.Animation.StartOffset ||
                std::memcmp(previous->Animation.Variants, track.Animation.Variants, sizeof(track.Animation.Variants));
            // Local speculative graph nodes are not host onsets. Remove them
            // before looking for the already-playing host group, otherwise
            // every blend update can restart a perfectly valid active clip.
            if (!DiscardLocalWorldQueue(controller, track.Animation.Track) ||
                !GuardedReplay(controller, packet, previous ? &prior : nullptr, track.Elapsed, true)) { success = false; break; }
        }
        // A layer the host no longer plays (a raised shield, a drawn bow) would
        // otherwise loop here until another clip happened to replace it.
        if (success && same)
            for (unsigned j = 0; j < old->second.State.Count; ++j)
            {
                const auto track = old->second.State.Tracks[j].Animation.Track;
                bool present = !track;
                for (unsigned i = 0; i < state.Count; ++i) present |= state.Tracks[i].Animation.Track == track;
                if (!present) StopTrack(controller, track);
            }
        g_applyingRemoteMotion = wasApplying;
        if (success)
        {
            g_worldPlayback[controller] = {object, handle, space, receivedAt, state};
            std::lock_guard<std::mutex> lock(g_authorityMutex);
            g_authority[controller] = {object, handle, space, receivedAt};
        }
        else
        {
            DropAuthority(controller);
            g_worldPlayback.erase(controller); // never freeze AI on failed replay
            g_worldRetryAfter[controller] = now + 250;
        }
        static ULONGLONG nextReport = 0;
        if (now >= nextReport)
        {
            Logger::WriteFormat(Logger::Level::Debug, "World authority controllers=%u behaviorHeld=%u movementHeld=%u queuesCancelled=%u lastReplay=%u",
                static_cast<unsigned>(g_worldPlayback.size()), g_worldBehaviorHeld.load(), g_worldMovementHeld.load(), g_worldQueueCancelled.load(), success ? 1u : 0u);
            nextReport = now + 5000;
        }
        return success;
    }

    void Initialize()
    {
        if (g_hookInstalled.load(std::memory_order_acquire))
            return;

        if (!kEnableMotionHook)
        {
            SetStatus("Motion hook disabled");
            Logger::Write(
                Logger::Level::Warning,
                "Motion replication hook disabled by build-time safety switch");
            return;
        }

        const uintptr_t target = RuntimeAddress(kMotionRequestIda);
        if (!target)
        {
            SetStatus("Motion hook target address unavailable");
            Logger::Write(
                Logger::Level::Error,
                "Motion replication hook skipped: sub_D405C0 target address unavailable");
            return;
        }

        const std::uint8_t expected[]{ 0x81, 0xEC, 0xA4, 0, 0, 0, 0x53, 0x55 };
        std::uint8_t actual[sizeof(expected)]{};
        if (!EngineRuntime::ReadBytes(target, actual, sizeof(actual)) ||
            std::memcmp(actual, expected, sizeof(actual)))
        {
            SetStatus("Animation ABI signature mismatch");
            Logger::Write(Logger::Level::Error, "D405C0 signature mismatch; animation hook not installed");
            return;
        }
        const std::uint8_t catalogExpected[]{ 0x83, 0xEC, 0x08, 0x53, 0x55, 0x8B, 0xE9 };
        std::uint8_t catalogActual[sizeof(catalogExpected)]{};
        if (!EngineRuntime::ReadBytes(RuntimeAddress(0x00CCB840), catalogActual, sizeof(catalogActual)) ||
            std::memcmp(catalogActual, catalogExpected, sizeof(catalogActual)))
        {
            SetStatus("Catalog activation ABI mismatch");
            Logger::Write(Logger::Level::Error, "CCB840 signature mismatch; animation hook not installed");
            return;
        }
        const std::uint8_t enqueueExpected[]{ 0x51, 0x53, 0x55, 0x56, 0x57, 0x8B, 0x7C, 0x24, 0x18 };
        const std::uint8_t startExpected[]{ 0x8B, 0x44, 0x24, 0x04, 0x8B, 0xD0, 0x6B, 0xD2, 0x5C };
        std::uint8_t enqueueActual[sizeof(enqueueExpected)]{}, startActual[sizeof(startExpected)]{};
        if (!EngineRuntime::ReadBytes(RuntimeAddress(0x00D1D5D0), enqueueActual, sizeof(enqueueActual)) ||
            std::memcmp(enqueueActual, enqueueExpected, sizeof(enqueueActual)) ||
            !EngineRuntime::ReadBytes(RuntimeAddress(0x00D42A50), startActual, sizeof(startActual)) ||
            std::memcmp(startActual, startExpected, sizeof(startActual)))
        {
            SetStatus("Animation playback ABI mismatch");
            Logger::Write(Logger::Level::Error, "D1D5D0/D42A50 signature mismatch; animation hook not installed");
            return;
        }
        oMotionRequest = reinterpret_cast<MotionRequestFn>(RuntimeAddress(0x00D1D5D0));
        g_hookTarget = reinterpret_cast<void*>(target);

        MH_STATUS status = MH_CreateHook(
            g_hookTarget,
            reinterpret_cast<void*>(&hConsumeMotion),
            reinterpret_cast<void**>(&oConsumeMotion));
        if (status != MH_OK)
        {
            SetStatus("Motion hook create failed");
            Logger::WriteFormat(
                Logger::Level::Error,
                "Motion replication hook create failed: status=%d target=0x%08X",
                static_cast<int>(status),
                static_cast<unsigned int>(target));
            return;
        }

        status = MH_EnableHook(g_hookTarget);
        if (status != MH_OK)
        {
            SetStatus("Motion hook enable failed");
            Logger::WriteFormat(
                Logger::Level::Error,
                "Motion replication hook enable failed: status=%d target=0x%08X",
                static_cast<int>(status),
                static_cast<unsigned int>(target));
            MH_RemoveHook(g_hookTarget);
            g_hookTarget = nullptr;
            oMotionRequest = nullptr;
            oConsumeMotion = nullptr;
            return;
        }

        g_hookInstalled.store(true, std::memory_order_release);
        // PartBehavior::update, called through vtable+34 by DA7090. It is
        // actor-specific and RET 4; do not suspend the global processor.
        const std::uint8_t behaviorExpected[]{0x56,0x57,0x33,0xFF,0x8B,0xF1};
        const std::uint8_t clearExpected[]{0x53,0x57,0x8B,0xF9,0x33,0xDB,0x56};
        std::uint8_t behaviorActual[sizeof(behaviorExpected)]{}, clearActual[sizeof(clearExpected)]{};
        void* behavior = reinterpret_cast<void*>(RuntimeAddress(0x00F248B0));
        if (EngineRuntime::ReadBytes(reinterpret_cast<uintptr_t>(behavior), behaviorActual, sizeof(behaviorActual)) &&
            !std::memcmp(behaviorActual, behaviorExpected, sizeof(behaviorActual)) &&
            EngineRuntime::ReadBytes(RuntimeAddress(0x00CE6910), clearActual, sizeof(clearActual)) &&
            !std::memcmp(clearActual, clearExpected, sizeof(clearActual)) &&
            MH_CreateHook(behavior, reinterpret_cast<void*>(&hBehaviorUpdate), reinterpret_cast<void**>(&oBehaviorUpdate)) == MH_OK)
        {
            if (MH_EnableHook(behavior) == MH_OK) g_behaviorTarget = behavior;
            else { MH_RemoveHook(behavior); oBehaviorUpdate = nullptr; }
        }
        // PartMotion::update, same vtable+34 slot and RET 4 as PartBehavior's.
        const std::uint8_t movementExpected[]{0x83,0xEC,0x1C,0x53,0x55,0x56,0x8B,0xF1,0x8A,0x46,0x68};
        std::uint8_t movementActual[sizeof(movementExpected)]{};
        void* movement = reinterpret_cast<void*>(RuntimeAddress(0x00FA5560));
        const std::uint8_t snapExpected[]{ 0x83, 0xEC, 0x18, 0x53, 0x8B, 0xD9, 0x8B, 0x43, 0x18 };
        const std::uint8_t resumeExpected[]{ 0x8A, 0x46, 0x68, 0x24, 0x01 }; // FA5568 reads the mark
        std::uint8_t snapActual[sizeof(snapExpected)]{}, resumeActual[sizeof(resumeExpected)]{};
        g_physicsSnapVerified = EngineRuntime::ReadBytes(RuntimeAddress(0x00F3CC60), snapActual, sizeof(snapActual)) &&
            !std::memcmp(snapActual, snapExpected, sizeof(snapActual)) &&
            EngineRuntime::ReadBytes(RuntimeAddress(0x00FA5568), resumeActual, sizeof(resumeActual)) &&
            !std::memcmp(resumeActual, resumeExpected, sizeof(resumeActual));
        if (!g_physicsSnapVerified) Logger::Write(Logger::Level::Warning, "Physics snap signature mismatch; held creatures may fall");
        if (g_behaviorTarget &&
            EngineRuntime::ReadBytes(reinterpret_cast<uintptr_t>(movement), movementActual, sizeof(movementActual)) &&
            !std::memcmp(movementActual, movementExpected, sizeof(movementActual)) &&
            MH_CreateHook(movement, reinterpret_cast<void*>(&hMovementUpdate), reinterpret_cast<void**>(&oMovementUpdate)) == MH_OK)
        {
            if (MH_EnableHook(movement) == MH_OK) g_movementTarget = movement;
            else { MH_RemoveHook(movement); oMovementUpdate = nullptr; }
        }
        const std::uint8_t layerExpected[]{ 0x53, 0x55, 0x56, 0x8B, 0xF1, 0x8B, 0x46, 0x3C, 0x83, 0xCA, 0xFF };
        std::uint8_t layerActual[sizeof(layerExpected)]{};
        void* layerEnd = reinterpret_cast<void*>(RuntimeAddress(0x00CD12D0));
        if (EngineRuntime::ReadBytes(reinterpret_cast<uintptr_t>(layerEnd), layerActual, sizeof(layerActual)) &&
            !std::memcmp(layerActual, layerExpected, sizeof(layerActual)) &&
            MH_CreateHook(layerEnd, reinterpret_cast<void*>(&hLayerEnd), reinterpret_cast<void**>(&oLayerEnd)) == MH_OK)
        {
            if (MH_EnableHook(layerEnd) == MH_OK) g_layerEndTarget = layerEnd;
            else { MH_RemoveHook(layerEnd); oLayerEnd = nullptr; }
        }
        if (!g_layerEndTarget) Logger::Write(Logger::Level::Warning, "Layer end hook unavailable; friends may flicker between animations");
        if (!g_movementTarget) Logger::Write(Logger::Level::Warning, "World NPC movement hook unavailable; positions are corrected but may jitter");
        Logger::Write(g_behaviorTarget ? "World NPC behavior hook installed; authority requires successful host animation replay" :
            "World NPC behavior hook unavailable; NPC AI remains local");
        SetStatus("Motion hook installed - no-scan mode");
        Logger::WriteFormat(
            Logger::Level::Success,
            "Motion replication hook installed: committed-playback sub_D405C0 runtime=0x%08X (no-scan hot path)",
            static_cast<unsigned int>(target));
    }

    void Shutdown()
    {
        if (!g_hookInstalled.exchange(false, std::memory_order_acq_rel))
            return;

        if (g_layerEndTarget)
        {
            MH_DisableHook(g_layerEndTarget);
            MH_RemoveHook(g_layerEndTarget);
            g_layerEndTarget = nullptr; oLayerEnd = nullptr;
        }
        if (g_movementTarget)
        {
            MH_DisableHook(g_movementTarget);
            MH_RemoveHook(g_movementTarget);
            g_movementTarget = nullptr; oMovementUpdate = nullptr;
        }
        if (g_behaviorTarget)
        {
            MH_DisableHook(g_behaviorTarget);
            MH_RemoveHook(g_behaviorTarget);
            g_behaviorTarget = nullptr; oBehaviorUpdate = nullptr;
        }

        if (g_hookTarget)
        {
            MH_DisableHook(g_hookTarget);
            MH_RemoveHook(g_hookTarget);
        }

        {
            std::lock_guard<std::mutex> lock(g_outgoingMutex);
            g_outgoingReadIndex = 0;
            g_outgoingCount = 0;
            g_latestMotion = {};
        }

        g_localControllerFast.store(0, std::memory_order_release);
        g_localPlayerIdFast.store(0, std::memory_order_release);
        g_canSendMotionFast.store(false, std::memory_order_release);
        g_hookTarget = nullptr;
        oMotionRequest = nullptr;
        oConsumeMotion = nullptr;
        SetStatus("Motion hook stopped");
        Logger::Write("Motion replication hook stopped");
    }

    void PumpRemoteMotionOnGameThread()
    {
        if (!g_hookInstalled.load(std::memory_order_acquire) || !oMotionRequest)
            return;

        // All controller discovery and network work happens here instead of in
        // D405C0. The hook also cancels speculative client queues for NPCs with
        // a valid host lease; other controllers retain the native path.
        RefreshNetworkFastState();
        RefreshLocalControllerCache();
        FlushOutgoingMotion();
        {
            std::size_t known = 0;
            for (const auto id : RemotePlayerManager::GetActiveProxyPlayerIds())
                if (const auto controller = ResolveRemoteController(id); controller && known < std::size(g_friendControllers))
                    g_friendControllers[known++].store(controller, std::memory_order_release);
            while (known < std::size(g_friendControllers)) g_friendControllers[known++].store(0, std::memory_order_release);
        }

        NetworkManager::MotionEventPacket packet{};
        for (unsigned read = 0; read < 32 && NetworkManager::PopMotionEvent(packet); ++read)
        {
            ++g_receivedPackets;
            if (!packet.ReceivedAtMs) packet.ReceivedAtMs = GetTickCount64();
            if (g_pendingIncoming.size() >= 128) { g_pendingIncoming.pop_front(); ++g_droppedPackets; }
            g_pendingIncoming.push_back(packet);
        }
        const auto localSpace = EngineRuntime::GetActorSpaceKey(PositionTracker::GetObjectHandle());
        const auto peers = NetworkManager::GetPeers();
        // The receive worker may timestamp a packet while this frame drains the queue.
        const auto now = GetTickCount64();
        const auto attempts = (std::min)(g_pendingIncoming.size(), static_cast<std::size_t>(kMaxIncomingMotionPerPump));
        for (std::size_t processed = 0; processed < attempts; ++processed)
        {
            packet = g_pendingIncoming.front(); g_pendingIncoming.pop_front();
            if (!localSpace || packet.SpaceKey != localSpace || now - packet.ReceivedAtMs > 750) { ++g_droppedPackets; continue; }
            g_lastHash.store(packet.MotionHash, std::memory_order_release);
            g_lastSequence.store(packet.PacketSequence, std::memory_order_release);

            if (packet.ActorNetId != 0 &&
                packet.ActorNetId == g_localPlayerIdFast.load(std::memory_order_acquire))
            {
                continue;
            }

            const auto peer = std::find_if(peers.begin(), peers.end(), [&](const NetworkManager::PeerInfo& value)
                { return value.PlayerId == packet.ActorNetId; });
            if (peer == peers.end() || !peer->Connected || !peer->HasSnapshot ||
                !peer->Snapshot.DefinitionHandle || peer->Snapshot.SpaceKey != packet.SpaceKey)
            { ++g_droppedPackets; continue; }
            const auto proxy = RemotePlayerManager::GetProxyDiagnostics(packet.ActorNetId);
            if (!proxy.Connected) { ++g_droppedPackets; continue; }
            const uintptr_t controller = proxy.AppearanceRefreshApplied ? ResolveRemoteController(packet.ActorNetId) : 0;
            if (!controller)
            {
                g_pendingIncoming.push_back(packet);
                continue;
            }

            const auto applied = g_appliedMotion.find({ packet.ActorNetId, packet.Animation.Track });
            if (applied != g_appliedMotion.end() && applied->second.Controller == controller &&
                (packet.PacketSequence == applied->second.Sequence ||
                 !AmalurNet::IsNewer(packet.PacketSequence, applied->second.Sequence))) continue;

            if (packet.Animation.Stopped)
            {
                if (applied != g_appliedMotion.end() && applied->second.Controller == controller)
                {
#ifdef AMALUR_TEST_HOOKS
                    const auto before = LayerText(controller);
#endif
                    g_applyingRemoteMotion = true;
                    StopTrack(controller, packet.Animation.Track);
                    g_applyingRemoteMotion = false;
#ifdef AMALUR_TEST_HOOKS
                    Logger::WriteFormat(Logger::Level::Debug, "LAYER t=%llu stop track=%u hash=%u before=%s after=%s", now, packet.Animation.Track, packet.MotionHash, before.c_str(), LayerText(controller).c_str());
#endif
                    g_appliedMotion[{ packet.ActorNetId, packet.Animation.Track }] = { controller, packet.PacketSequence, packet };
                }
                continue;
            }
            g_applyingRemoteMotion = true;
            const auto* previous = applied != g_appliedMotion.end() && applied->second.Controller == controller &&
                !applied->second.Packet.Animation.Stopped
                ? &applied->second.Packet : nullptr;
#ifdef AMALUR_TEST_HOOKS
            const auto before = LayerText(controller);
#endif
            const bool replayed = GuardedReplay(controller, packet, previous);
#ifdef AMALUR_TEST_HOOKS
            if (packet.Animation.PlaybackStarted || LayerText(controller) != before)
                Logger::WriteFormat(Logger::Level::Debug, "LAYER t=%llu play track=%u hash=%u started=%u ok=%u before=%s after=%s", now, packet.Animation.Track, packet.MotionHash, packet.Animation.PlaybackStarted, replayed, before.c_str(), LayerText(controller).c_str());
#endif
            g_applyingRemoteMotion = false;

            if (replayed)
            {
                g_appliedMotion[{ packet.ActorNetId, packet.Animation.Track }] = { controller, packet.PacketSequence, packet };
                ++g_replayCount;
                SetStatus("Remote motion replayed");
            }
            else
            {
                ++g_droppedPackets;
                SetStatus("Remote motion replay failed");

                const ULONGLONG now = GetTickCount64();
                if (now - g_lastReplayDropLog >= 2000)
                {
                    g_lastReplayDropLog = now;
                    Logger::WriteFormat(
                        Logger::Level::Warning,
                        "Motion replay failed actor=%u hash=0x%08X controller=0x%08X",
                        packet.ActorNetId,
                        packet.MotionHash,
                        static_cast<unsigned int>(controller));
                }
            }
        }
        static ULONGLONG nextIdleCheck = 0;
        if (now >= nextIdleCheck)
        {
            nextIdleCheck = now + 250;
            for (const auto id : RemotePlayerManager::GetActiveProxyPlayerIds())
            {
                const auto proxy = RemotePlayerManager::GetProxyDiagnostics(id);
                if (!proxy.Connected || !proxy.AppearanceRefreshApplied) continue;
                const auto controller = ResolveRemoteController(id);
                NetworkManager::MotionEventPacket idle{};
                if (!controller || !BuildIdleRecovery(controller, &idle)) continue;
                idle.ActorNetId = id;
                g_applyingRemoteMotion = true;
                const bool recovered = GuardedReplay(controller, idle, nullptr);
                g_applyingRemoteMotion = false;
                if (recovered) Logger::WriteFormat(Logger::Level::Debug, "Recovered empty remote animation controller player=%u", id);
            }
        }
        if (now - g_lastMotionSummary >= 5000)
        {
            g_lastMotionSummary = now;
            std::uint32_t localClock = 0;
            const auto localController = g_localControllerFast.load();
            const bool clockReadable = localController && SafeRead(localController + 0x24, localClock);
            Logger::WriteFormat(Logger::Level::Debug,
                "Motion counters sent=%llu received=%llu replayed=%llu dropped=%llu pending=%u local=0x%08X hook=%llu localRequests=%llu",
                g_sentPackets.load(), g_receivedPackets.load(), g_replayCount.load(), g_droppedPackets.load(),
                static_cast<unsigned>(g_pendingIncoming.size()), static_cast<unsigned>(g_localControllerFast.load()), g_hookCalls.load(), g_localRequests.load());
            Logger::WriteFormat(Logger::Level::Debug, "Local animation clock readable=%u tick=%u layersHeld=%u",
                clockReadable ? 1u : 0u, localClock, g_layersHeld.load());
        }
    }

    void InvalidateRemoteController(std::uint32_t actorNetId)
    {
        for (auto it = g_appliedMotion.begin(); it != g_appliedMotion.end();)
            if (it->first.first == actorNetId) it = g_appliedMotion.erase(it); else ++it;
        g_remoteActorStateIndex.store(-1, std::memory_order_release);

        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_lastRemoteController = 0;
        g_lastRemoteRuntimeObject = 0;
        g_lastRemoteActorNetId = 0;
        g_remoteActorStateEntry = 0;
        g_remoteActorStateComponent = 0;
        g_remoteActorStateHandle = 0;
        g_remoteControllerQueue = 0;
        g_remoteControllerA8 = 0;
        g_remoteControllerAC = 0;
        g_remoteControllerB4 = 0;
        g_status = "Remote proxy spawned; waiting for Component-7 controller";
    }

    void ResetForWorldTransition()
    {
        ClearWorldActors();
        g_pendingIncoming.clear();
        g_appliedMotion.clear();
        g_nextStateResend = 0;
        g_localControllerFast.store(0, std::memory_order_release);
        g_localPlayerIdFast.store(0, std::memory_order_release);
        g_canSendMotionFast.store(false, std::memory_order_release);
        g_localActorStateIndex.store(-1, std::memory_order_release);
        g_remoteActorStateIndex.store(-1, std::memory_order_release);

        {
            std::lock_guard<std::mutex> lock(g_outgoingMutex);
            g_outgoingReadIndex = 0;
            g_outgoingCount = 0;
            g_latestMotion = {};
        }

        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_localRuntimeObject = 0;
            g_localController = 0;
            g_lastRemoteController = 0;
            g_lastRemoteRuntimeObject = 0;
            g_lastRemoteActorNetId = 0;
            g_localActorStateEntry = 0;
            g_remoteActorStateEntry = 0;
            g_remoteActorStateComponent = 0;
            g_remoteActorStateHandle = 0;
            g_localControllerQueue = 0;
            g_remoteControllerQueue = 0;
            g_localControllerA8 = 0;
            g_localControllerAC = 0;
            g_localControllerB4 = 0;
            g_remoteControllerA8 = 0;
            g_remoteControllerAC = 0;
            g_remoteControllerB4 = 0;
            g_status = "World transition - motion controller caches cleared";
        }

        g_nextLocalControllerRefresh = 0;
        g_nextNetworkCacheRefresh = 0;

        // Drop old incoming animation events. They reference the previous
        // world's actor/controller graph and must never be replayed after load.
        NetworkManager::MotionEventPacket packet{};
        int drained = 0;
        while (drained++ < 256 && NetworkManager::PopMotionEvent(packet))
        {
        }
    }

    Stats GetStats()
    {
        Stats stats{};
        stats.HookInstalled = g_hookInstalled.load(std::memory_order_acquire);
        stats.LastHash = g_lastHash.load(std::memory_order_acquire);
        stats.LastSequence = g_lastSequence.load(std::memory_order_acquire);
        stats.SentPackets = g_sentPackets.load(std::memory_order_acquire);
        stats.ReceivedPackets = g_receivedPackets.load(std::memory_order_acquire);
        stats.DroppedPackets = g_droppedPackets.load(std::memory_order_acquire);
        stats.ReplayCount = g_replayCount.load(std::memory_order_acquire);
        stats.ControllerComponentIndex = -1;
        stats.LocalActorStateIndex = g_localActorStateIndex.load(std::memory_order_acquire);
        stats.RemoteActorStateIndex = g_remoteActorStateIndex.load(std::memory_order_acquire);

        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            stats.LocalController = g_localController;
            stats.LastRemoteController = g_lastRemoteController;
            stats.LocalActorStateEntry = g_localActorStateEntry;
            stats.RemoteActorStateEntry = g_remoteActorStateEntry;
            stats.RemoteActorStateComponent = g_remoteActorStateComponent;
            stats.RemoteActorStateHandle = g_remoteActorStateHandle;
            stats.LocalControllerQueue = g_localControllerQueue;
            stats.RemoteControllerQueue = g_remoteControllerQueue;
            stats.LocalControllerA8 = g_localControllerA8;
            stats.LocalControllerAC = g_localControllerAC;
            stats.LocalControllerB4 = g_localControllerB4;
            stats.RemoteControllerA8 = g_remoteControllerA8;
            stats.RemoteControllerAC = g_remoteControllerAC;
            stats.RemoteControllerB4 = g_remoteControllerB4;
            stats.Status = g_status;
        }

        return stats;
    }
}
