#include "WorldActorSync.h"
#include "EngineRuntime.h"
#include "NetworkManager.h"
#include "PositionTracker.h"
#include "RemotePlayerManager.h"
#include "Logger.h"
#include "NativeVisualCalls.h"
#include "MotionReplication.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <Windows.h>
#include <chrono>
#include <map>
#include <mutex>
#include <iterator>
#include <limits>
#include <set>
#include <vector>

namespace
{
    struct Binding { std::uint32_t Index = 0, Handle = 0; bool Animated = false; };
    std::map<std::uint32_t, Binding> bindings, scanning;
    std::set<std::uint32_t> duplicateKeys;
    struct Pose
    {
        NetworkManager::Vec3 Position{}; float Rotation[4]{0,0,0,1};
        ULONGLONG Time = 0, LastSample = 0; std::uint32_t Handle = 0;
        uintptr_t Object = 0;
        std::uint32_t HealthSequence = 0; bool HasHealthSequence = false;
    };
    std::map<std::uint32_t, Pose> poses;
    struct RenderLease
    {
        uintptr_t Object = 0, Transform = 0;
        std::uint32_t Handle = 0, LocalSpace = 0;
        alignas(16) unsigned char Matrix[0x30]{};
        ULONGLONG Received = 0;
    };
    std::map<uintptr_t, RenderLease> renderLeases; // guarded value snapshots
    std::mutex renderLeaseMutex;
    void ClearRenderLeases() { std::lock_guard<std::mutex> lock(renderLeaseMutex); renderLeases.clear(); }
    void EraseRenderLease(uintptr_t rendering) { std::lock_guard<std::mutex> lock(renderLeaseMutex); renderLeases.erase(rendering); }
    std::map<std::uint32_t, ULONGLONG> retryAfter;
    unsigned appliedCount = 0, failedCount = 0;
    std::atomic<unsigned> renderCorrections{0};
    unsigned motionApplied = 0, motionFailed = 0;
    unsigned healthMatched = 0, healthDeferred = 0;
    std::size_t applyCursor = 0;
    ULONGLONG nextCapture = 0;
    struct CapturedMotion
    {
        AmalurNet::WorldMotionState State{}; ULONGLONG Time = 0;
        uintptr_t Object = 0; std::uint32_t Handle = 0;
    };
    std::map<std::uint32_t, CapturedMotion> capturedMotion;
    std::size_t motionCursor = 0;

    void ReleaseActor(std::uint32_t handle)
    {
        MotionReplication::ReleaseWorldActor(handle);
        std::lock_guard<std::mutex> lock(renderLeaseMutex);
        for (auto it = renderLeases.begin(); it != renderLeases.end();)
            if (it->second.Handle == handle) it = renderLeases.erase(it); else ++it;
    }

    void SelectHostActors(const std::vector<NetworkManager::WorldActorObservation>& actors, std::uint32_t space)
    {
        if (bindings.size() <= 128) return;
        // Rank loaded actors around every player in this space. A client
        // exploring away from the host still needs its nearby actors.
        const auto localPosition = PositionTracker::GetPosition();
        std::vector<NetworkManager::Vec3> origins{{localPosition.X, localPosition.Y, localPosition.Z}};
        for (const auto& peer : NetworkManager::GetPeers())
        {
            if (peer.Connected && peer.HasSnapshot && peer.HasTransform &&
                peer.Snapshot.SpaceKey == space && peer.Snapshot.DefinitionHandle &&
                GetTickCount64() - peer.LastTransformMs <= 1500)
                origins.push_back(peer.Position);
        }
        struct Candidate { std::uint32_t Key; bool Animated; double Distance; };
        std::vector<Candidate> ranked;
        ranked.reserve(bindings.size());
        for (const auto& actor : actors)
        {
            const auto found = bindings.find(actor.EntityKey);
            if (found == bindings.end()) continue;
            double nearest = (std::numeric_limits<double>::max)();
            for (const auto& origin : origins)
            {
                const double x = double(actor.Position.X) - origin.X;
                const double y = double(actor.Position.Y) - origin.Y;
                const double z = double(actor.Position.Z) - origin.Z;
                nearest = (std::min)(nearest, x*x + y*y + z*z);
            }
            ranked.push_back({actor.EntityKey, found->second.Animated, nearest});
        }
        std::partial_sort(ranked.begin(), ranked.begin()+128, ranked.end(),
            [](const Candidate& left, const Candidate& right) {
                if (left.Animated != right.Animated) return left.Animated;
                if (left.Distance != right.Distance) return left.Distance < right.Distance;
                return left.Key < right.Key;
            });
        for (auto it = ranked.begin()+128; it != ranked.end(); ++it) bindings.erase(it->Key);
    }

    bool ReadActor(const Binding& binding, std::uint32_t key, std::uint32_t localSpace,
        const std::set<std::uint32_t>& excluded, uintptr_t& object, uintptr_t& transform)
    {
        std::uint32_t currentKey = 0, handle = 0, actorSpace = 0;
        if (!EngineRuntime::GetPersistentActorAt(binding.Index, currentKey, handle) ||
            currentKey != key || handle != binding.Handle || excluded.count(handle)) return false;
        object = EngineRuntime::ResolveActorHandle(handle);
        if (!object || !EngineRuntime::IsActiveObject(object) ||
            !EngineRuntime::Read(object + 0xEC, actorSpace) || actorSpace != localSpace) return false;
        transform = EngineRuntime::GetComponent(object, 6, true);
        return transform && EngineRuntime::GetComponent(object, 7, true);
    }

    bool ApplyPose(uintptr_t object, uintptr_t transform, const Pose& pose, bool rotate, bool publish = true)
    {
        const auto target = EngineRuntime::RuntimeAddress(0x00F5DD50);
        const unsigned char expected[]{0x83,0xEC,0x0C,0x53,0x55,0x56,0x57};
        unsigned char actual[sizeof(expected)]{};
        if (!EngineRuntime::ReadBytes(target, actual, sizeof(actual)) || std::memcmp(actual, expected, sizeof(actual))) return false;
        __try
        {
            const float position[4]{pose.Position.X, pose.Position.Y, pose.Position.Z, 1};
            if (rotate) std::memcpy(reinterpret_cast<void*>(transform + 0x34), pose.Rotation, sizeof(pose.Rotation));
            using Move = int(__thiscall*)(void*, const void*);
            reinterpret_cast<Move>(target)(reinterpret_cast<void*>(transform), position);
            const auto rendering = EngineRuntime::GetComponent(object, 7, true);
            if (publish && rendering) NativeVisualCalls::UpdateWorldTransform(EngineRuntime::RuntimeAddress(0x00F3DBD0), reinterpret_cast<void*>(rendering));
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    void PublishRender(uintptr_t rendering)
    {
        __try { NativeVisualCalls::UpdateWorldTransform(EngineRuntime::RuntimeAddress(0x00F3DBD0), reinterpret_cast<void*>(rendering)); }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    void UpdateActors(NetworkManager::Mode mode, std::uint32_t space, std::uint32_t localSpace,
        const std::set<std::uint32_t>& excluded, ULONGLONG now)
    {
        if (mode == NetworkManager::Mode::Host && !bindings.empty())
        {
            // Asset/name lookups are more expensive than transforms. Amortize
            // animation baselines across frames instead of hitching on join.
            const auto start = std::chrono::steady_clock::now();
            auto it = bindings.begin();
            std::advance(it, motionCursor % bindings.size());
            for (unsigned n = 0; n < (std::min)(bindings.size(), std::size_t(16)); ++n)
            {
                if (n && std::chrono::steady_clock::now() - start > std::chrono::milliseconds(2)) break;
                uintptr_t object = 0, transform = 0;
                if (it->second.Animated && ReadActor(it->second, it->first, localSpace, excluded, object, transform))
                {
                    auto& capture = capturedMotion[it->first];
                    MotionReplication::CaptureWorldActor(object, capture.State);
                    capture.Time = now;
                    capture.Object = object; capture.Handle = it->second.Handle;
                }
                else capturedMotion.erase(it->first);
                ++motionCursor;
                if (++it == bindings.end()) it = bindings.begin();
            }
            for (auto old = capturedMotion.begin(); old != capturedMotion.end();)
                if (!bindings.count(old->first) || now - old->second.Time > 500) old = capturedMotion.erase(old); else ++old;
        }
        if (mode == NetworkManager::Mode::Host && now >= nextCapture)
        {
            nextCapture = now + 100;
            std::vector<NetworkManager::WorldActorObservation> current;
            for (const auto& entry : bindings)
            {
                uintptr_t object = 0, transform = 0;
                if (!ReadActor(entry.second, entry.first, localSpace, excluded, object, transform)) continue;
                NetworkManager::WorldActorObservation actor{};
                actor.SpaceKey = space; actor.EntityKey = entry.first;
                if (!EngineRuntime::Read(transform + 0x24, actor.Position) || !std::isfinite(actor.Position.X) || !std::isfinite(actor.Position.Y) || !std::isfinite(actor.Position.Z)) continue;
                actor.HasRotation = EngineRuntime::ReadBytes(transform + 0x34, actor.Rotation, sizeof(actor.Rotation));
                EngineRuntime::GetActorHealth(object, actor.Health, actor.MaxHealth);
                const auto motion = capturedMotion.find(entry.first);
                if (motion != capturedMotion.end() && motion->second.Object == object &&
                    motion->second.Handle == entry.second.Handle) actor.Motion = motion->second.State;
                current.push_back(actor);
            }
            NetworkManager::PublishWorldActors(current);
        }
        if (mode != NetworkManager::Mode::Client) return;
        std::vector<NetworkManager::WorldActorObservation> host;
        if (!NetworkManager::GetHostWorldActors(host)) return; // contention is not a disconnect
        // Sample after copying the roster. The receive worker can run during Pump.
        now = GetTickCount64();
        if (host.empty()) { poses.clear(); ClearRenderLeases(); retryAfter.clear(); MotionReplication::ClearWorldActors(); return; }
        std::set<std::uint32_t> currentKeys;
        for (const auto& actor : host)
            if (actor.SpaceKey == space && now - actor.ReceivedAtMs <= 1500) currentKeys.insert(actor.EntityKey);
        for (auto it = poses.begin(); it != poses.end();)
            if (!currentKeys.count(it->first) || !bindings.count(it->first))
            {
                ReleaseActor(it->second.Handle); retryAfter.erase(it->first);
                it = poses.erase(it);
            }
            else ++it;
        if (applyCursor >= host.size()) applyCursor = 0;
        // Round robin bounds native work and prevents later keys starving.
        const auto start = std::chrono::steady_clock::now();
        const auto attempts = (std::min)(host.size(), std::size_t(32));
        for (std::size_t i = 0; i < attempts; ++i)
        {
            if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(2)) break;
            const auto& actor = host[applyCursor++ % host.size()];
            const auto binding = bindings.find(actor.EntityKey);
            if (binding == bindings.end() || actor.SpaceKey != space || now - actor.ReceivedAtMs > 1500) continue;
            if (retryAfter[actor.EntityKey] > now) continue;
            uintptr_t object = 0, transform = 0;
            if (!ReadActor(binding->second, actor.EntityKey, localSpace, excluded, object, transform))
            {
                const auto previous = poses.find(actor.EntityKey);
                if (previous != poses.end())
                {
                    ReleaseActor(previous->second.Handle);
                    poses.erase(previous);
                }
                retryAfter.erase(actor.EntityKey);
                continue;
            }
            auto& pose = poses[actor.EntityKey];
            if (!pose.Time || pose.Handle != binding->second.Handle || pose.Object != object)
            {
                if (pose.Handle) ReleaseActor(pose.Handle);
                pose.HasHealthSequence = false;
                // First authoritative sample must align the worlds immediately;
                // interpolating from independent client AI leaves a visible join gap.
                pose.Position = actor.Position;
                if (actor.HasRotation) std::memcpy(pose.Rotation, actor.Rotation, sizeof(pose.Rotation));
                else if (!EngineRuntime::ReadBytes(transform + 0x34, pose.Rotation, sizeof(pose.Rotation))) continue;
                pose.Handle = binding->second.Handle; pose.Object = object; pose.Time = now;
            }
            const double dx = double(actor.Position.X) - pose.Position.X;
            const double dy = double(actor.Position.Y) - pose.Position.Y;
            const double dz = double(actor.Position.Z) - pose.Position.Z;
            // Teleports and long update gaps should not drag actors through walls.
            const bool sampleGap = pose.LastSample && actor.ReceivedAtMs > pose.LastSample &&
                actor.ReceivedAtMs - pose.LastSample > 1500;
            const bool discontinuity = sampleGap || now - pose.Time > 1500 || dx*dx + dy*dy + dz*dz > 1500.0*1500.0;
            const float blend = discontinuity ? 1.0f : 1.0f - std::exp(-static_cast<float>(now - pose.Time) / 100.0f);
            const auto approach = [blend](float a, float b) { return a + (b - a) * blend; };
            pose.Position = {approach(pose.Position.X, actor.Position.X), approach(pose.Position.Y, actor.Position.Y), approach(pose.Position.Z, actor.Position.Z)};
            if (actor.HasRotation)
            {
                float dot = 0; for (unsigned v = 0; v < 4; ++v) dot += pose.Rotation[v] * actor.Rotation[v];
                float length = 0;
                for (unsigned v = 0; v < 4; ++v) { pose.Rotation[v] = approach(pose.Rotation[v], dot < 0 ? -actor.Rotation[v] : actor.Rotation[v]); length += pose.Rotation[v] * pose.Rotation[v]; }
                if (!std::isfinite(length) || length < 0.0001f) continue;
                for (float& v : pose.Rotation) v /= std::sqrt(length);
            }
            pose.Time = now;
            pose.LastSample = actor.ReceivedAtMs;
            if (!std::isfinite(pose.Position.X) || !std::isfinite(pose.Position.Y) || !std::isfinite(pose.Position.Z)) continue;
            NetworkManager::Vec3 current{};
            if (!EngineRuntime::Read(transform + 0x24, current)) continue;
            float delta = std::fabs(current.X-pose.Position.X) + std::fabs(current.Y-pose.Position.Y) + std::fabs(current.Z-pose.Position.Z);
            float rotationDelta = 0;
            if (actor.HasRotation)
            {
                float rotation[4]{};
                if (!EngineRuntime::ReadBytes(transform + 0x34, rotation, sizeof(rotation))) continue;
                float direct = 0, opposite = 0;
                for (unsigned v = 0; v < 4; ++v) { direct += std::fabs(rotation[v]-pose.Rotation[v]); opposite += std::fabs(rotation[v]+pose.Rotation[v]); }
                rotationDelta = (std::min)(direct, opposite);
            }
            const auto rendering = EngineRuntime::GetComponent(object, 7, true);
            if (delta >= 0.05f || rotationDelta >= 0.0001f)
            {
                if (ApplyPose(object, transform, pose, actor.HasRotation, false)) ++appliedCount;
                else
                {
                    EraseRenderLease(rendering); ++failedCount;
                    retryAfter[actor.EntityKey] = now + 2000; pose.Time = 0;
                    MotionReplication::ApplyWorldActor(object, binding->second.Handle, localSpace, {}, 0);
                    continue;
                }
            }
            if (rendering)
            {
                RenderLease lease{};
                lease.Object = object; lease.Transform = transform;
                lease.Handle = binding->second.Handle; lease.LocalSpace = localSpace;
                lease.Received = actor.ReceivedAtMs;
                if (EngineRuntime::ReadBytes(transform + 0x54, lease.Matrix, sizeof(lease.Matrix)))
                {
                    std::lock_guard<std::mutex> lock(renderLeaseMutex);
                    renderLeases[rendering] = lease;
                }
                else EraseRenderLease(rendering);
                if (delta >= 0.05f || rotationDelta >= 0.0001f) PublishRender(rendering);
            }
            if (MotionReplication::ApplyWorldActor(object, binding->second.Handle, localSpace, actor.Motion, actor.ReceivedAtMs)) ++motionApplied;
            else if (actor.Motion.Count) ++motionFailed;
            if (actor.MaxHealth && (!pose.HasHealthSequence || pose.HealthSequence != actor.Sequence))
            {
                pose.HasHealthSequence = true; pose.HealthSequence = actor.Sequence;
                // ReadActor excluded local/remote players and revalidated the
                // persistent binding. Run health last: native notifications
                // can invalidate components. Retry only with another snapshot.
                if (EngineRuntime::ApplyLivingActorHealth(binding->second.Handle, object, actor.Health, actor.MaxHealth)) ++healthMatched;
                else ++healthDeferred;
            }
        }
        {
            std::lock_guard<std::mutex> lock(renderLeaseMutex);
            for (auto it = renderLeases.begin(); it != renderLeases.end();)
                if (now - it->second.Received > 1500) it = renderLeases.erase(it); else ++it;
        }
        for (auto it = retryAfter.begin(); it != retryAfter.end();)
            if (it->second <= now) it = retryAfter.erase(it); else ++it;
        for (auto it = poses.begin(); it != poses.end();)
            if (now - it->second.Time > 3000)
            { ReleaseActor(it->second.Handle); it = poses.erase(it); }
            else ++it;
    }
}

namespace WorldActorSync
{
    uintptr_t PrepareRenderMatrix(uintptr_t rendering)
    {
        if (NetworkManager::GetMode() != NetworkManager::Mode::Client) return 0;
        RenderLease lease{};
        {
            std::lock_guard<std::mutex> lock(renderLeaseMutex);
            const auto found = renderLeases.find(rendering);
            if (found == renderLeases.end()) return 0;
            lease = found->second;
        }
        std::uint32_t actorSpace = 0;
        if (GetTickCount64() - lease.Received > 1500 ||
            lease.Handle == PositionTracker::GetObjectHandle() ||
            EngineRuntime::GetActorDefinitionHandle(PositionTracker::GetRuntimeObject()) != lease.LocalSpace ||
            EngineRuntime::ResolveActorHandle(lease.Handle) != lease.Object ||
            !EngineRuntime::IsActiveObject(lease.Object) ||
            !EngineRuntime::Read(lease.Object + 0xEC, actorSpace) || actorSpace != lease.LocalSpace ||
            EngineRuntime::GetComponent(lease.Object, 6, true) != lease.Transform ||
            EngineRuntime::GetComponent(lease.Object, 7, true) != rendering) return 0;
        // The native consumer receives a stable value on its own thread.
        // No C6 writes or native position setters are performed here.
        alignas(16) thread_local unsigned char matrix[0x30];
        std::memcpy(matrix, lease.Matrix, sizeof(matrix));
        ++renderCorrections; // accepted host matrix publications
        return reinterpret_cast<uintptr_t>(matrix);
    }

    void Pump()
    {
        using Clock = std::chrono::steady_clock;
        static std::uint32_t space = 0, cursor = 0, scanCount = 0;
        static auto previousMode = NetworkManager::Mode::Offline;
        static uintptr_t scanTable = 0;
        static uintptr_t localOwner = 0;
        static std::uint32_t previousJoin = 0;
        static ULONGLONG nextScan = 0, nextReport = 0;
        static std::vector<NetworkManager::WorldActorObservation> actors;
        const auto now = GetTickCount64();
        const auto mode = NetworkManager::GetMode();
        const auto join = NetworkManager::GetJoinGeneration();
        const auto local = PositionTracker::GetRuntimeObject();
        const auto key = mode == NetworkManager::Mode::Offline ? 0 :
            EngineRuntime::GetActorSpaceKey(PositionTracker::GetObjectHandle());
        if (!key || !local)
        {
            space = cursor = scanCount = 0; scanTable = 0; localOwner = 0; actors.clear(); nextScan = 0;
            bindings.clear(); scanning.clear(); poses.clear(); ClearRenderLeases(); retryAfter.clear(); duplicateKeys.clear(); nextCapture = 0;
            MotionReplication::ClearWorldActors();
            capturedMotion.clear(); motionCursor = 0;
            NetworkManager::PublishWorldActors({});
            return;
        }
        // Host/Join can replace a session while the same character stays in
        // the same space. Never carry client leases or a host census across it.
        if (space != key || previousMode != mode || localOwner != local || previousJoin != join)
        {
            space = key; cursor = 0; actors.clear(); nextScan = 0;
            bindings.clear(); scanning.clear(); poses.clear(); ClearRenderLeases(); retryAfter.clear(); duplicateKeys.clear(); nextCapture = 0;
            MotionReplication::ClearWorldActors();
            capturedMotion.clear(); motionCursor = 0;
            NetworkManager::PublishWorldActors({});
        }
        static ULONGLONG nextClock = 0, nextClockLog = 0;
        if (now >= nextClock)
        {
            nextClock = now + 250;
            std::uint32_t localTime = 0;
            if (EngineRuntime::ReadWorldClock(localTime))
            {
                auto hostTime = localTime;
                if (NetworkManager::ExchangeWorldClock(key, hostTime))
                {
                    const auto delta = (std::max)(localTime,hostTime) - (std::min)(localTime,hostTime);
                    if ((std::min)(delta, AmalurNet::WorldDayTicks - delta) > 60000 &&
                        EngineRuntime::AlignWorldClock(hostTime) && now >= nextClockLog)
                    {
                        Logger::WriteFormat(Logger::Level::Info, "World clock aligned space=%08X localMinute=%u hostMinute=%u",
                            key, localTime / 60000, hostTime / 60000);
                        nextClockLog = now + 5000;
                    }
                }
            }
        }
        previousMode = mode;
        previousJoin = join;
        localOwner = local;
        std::uint32_t count = 0, localSpaceHandle = 0;
        const auto table = EngineRuntime::GetPersistentActorTable(count);
        if (!table || !EngineRuntime::Read(local + 0xEC, localSpaceHandle)) return;
        if (table != scanTable || count != scanCount)
        { cursor = 0; actors.clear(); scanning.clear(); duplicateKeys.clear(); scanTable = table; scanCount = count; }
        std::set<std::uint32_t> excluded{PositionTracker::GetObjectHandle()};
        for (const auto id : RemotePlayerManager::GetActiveProxyPlayerIds())
            excluded.insert(RemotePlayerManager::GetProxyDiagnostics(id).ObjectHandle);
        UpdateActors(mode, space, localSpaceHandle, excluded, now);
        if (now < nextScan) return;
        const auto start = Clock::now();
        // Limit both resource-slot reads and elapsed time; never scan the whole world
        // in one Present. Native AI takeover requires a successful motion replay.
        for (unsigned scanned = 0; cursor < count && scanned < 128; ++scanned, ++cursor)
        {
            if (Clock::now() - start > std::chrono::milliseconds(1)) break;
            std::uint32_t handle = 0, entityKey = 0;
            if (!EngineRuntime::GetPersistentActorAt(cursor, entityKey, handle) || excluded.count(handle)) continue;
            const auto object = EngineRuntime::ResolveActorHandle(handle);
            if (!object || !EngineRuntime::IsActiveObject(object)) continue;
            std::uint32_t actorSpace = 0;
            if (!EngineRuntime::Read(object + 0xEC, actorSpace) || actorSpace != localSpaceHandle) continue;
            const auto transform = EngineRuntime::GetComponent(object, 6, true);
            if (!transform || !EngineRuntime::GetComponent(object, 7, true)) continue;
            NetworkManager::WorldActorObservation actor{};
            actor.SpaceKey = space; actor.EntityKey = entityKey;
            EngineRuntime::GetActorHealth(object, actor.Health, actor.MaxHealth);
            if (!EngineRuntime::Read(transform + 0x24, actor.Position) || !std::isfinite(actor.Position.X) || !std::isfinite(actor.Position.Y) || !std::isfinite(actor.Position.Z)) continue;
            // Discard oversized censuses whole: truncation could hide duplicates.
            if (actors.size() >= 4096)
            {
                actors.clear(); scanning.clear(); duplicateKeys.clear(); bindings.clear(); poses.clear(); ClearRenderLeases(); cursor = 0; nextScan = now + 2000;
                MotionReplication::ClearWorldActors();
                capturedMotion.clear(); motionCursor = 0;
                NetworkManager::PublishWorldActors({}); return;
            }
            if (!scanning.emplace(entityKey, Binding{cursor, handle, MotionReplication::HasWorldController(object)}).second) duplicateKeys.insert(entityKey);
            actors.push_back(actor);
        }
        if (cursor < count) return;
        for (auto duplicate : duplicateKeys) scanning.erase(duplicate);
        bindings.swap(scanning);
        if (mode == NetworkManager::Mode::Host) SelectHostActors(actors, space);
        scanning.clear(); duplicateKeys.clear();
        if (mode == NetworkManager::Mode::Client && now >= nextReport)
        {
            std::map<std::uint32_t, unsigned> keys;
            for (const auto& actor : actors) ++keys[actor.EntityKey];
            const auto host = NetworkManager::GetHostWorldActors();
            unsigned matched = 0, ambiguous = 0, healthSamples = 0;
            for (const auto& actor : host)
            {
                if (actor.MaxHealth) ++healthSamples;
                const auto found = keys.find(actor.EntityKey);
                if (found == keys.end()) continue;
                if (found->second == 1) ++matched; else ++ambiguous;
            }
            Logger::WriteFormat(Logger::Level::Info,
                "World observation space=%08X local=%u host=%u uniqueMatches=%u ambiguous=%u health=%u applied=%u failed=%u renderCorrections=%u motionApplied=%u motionFailed=%u healthMatched=%u healthDeferred=%u",
                space, static_cast<unsigned>(actors.size()), static_cast<unsigned>(host.size()), matched, ambiguous, healthSamples, appliedCount, failedCount, renderCorrections.load(), motionApplied, motionFailed, healthMatched, healthDeferred);
            nextReport = now + 5000;
        }
        actors.clear(); cursor = 0; nextScan = now + 500;
    }
}
