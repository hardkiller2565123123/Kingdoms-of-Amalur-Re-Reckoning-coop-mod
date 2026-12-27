#include "world/WorldActorSync.h"
#include "visual/MotionBuffer.h"
#include "engine/EngineRuntime.h"
#include "network/NetworkManager.h"
#include "player/PositionTracker.h"
#include "player/RemotePlayerManager.h"
#include "core/Logger.h"
#include "engine/NativeVisualCalls.h"
#include "visual/MotionReplication.h"
#include "core/Config.h"
#include "testing/TestRecorder.h"
#include <string>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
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
    struct Binding { std::uint32_t Index = 0, Handle = 0; bool Animated = false, NamedRuntimeActor = false; std::uint32_t RigKey = 0;
        std::uint32_t TypeKey = 0; bool Creature = false; }; // TypeKey: the map key names one spawned instance
    std::map<std::uint32_t, Binding> bindings, scanning;
    std::set<std::uint32_t> duplicateKeys, censusHandles;
    struct Pose
    {
        std::uint32_t FactionSequence = 0;
        NetworkManager::Vec3 Position{}; float Rotation[4]{0,0,0,1};
        ULONGLONG Time = 0; std::uint32_t Handle = 0;
        MotionBuffer Motion;
        uintptr_t Object = 0;
        std::uint32_t GatewaySequence = 0; bool HasGatewaySequence = false;
        std::uint32_t HealthSequence = 0; bool HasHealthSequence = false, DeathRequested = false;
        // Last health/gate this mod saw or wrote. A difference is a local event
        // (this player's hit, this player's lever) that belongs to the host.
        bool HasLocalHealth = false, HasLocalGate = false, LocalGateOpen = false;
        std::uint32_t LocalHealth = 0;
        ULONGLONG HealthHold = 0, GateHold = 0;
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
    std::map<std::uint32_t, std::pair<uintptr_t, std::int32_t>> pausedRegeneration;
    std::size_t applyCursor = 0;
    ULONGLONG nextCapture = 0;
    struct CapturedMotion
    {
        AmalurNet::WorldMotionState State{}; ULONGLONG Time = 0;
        uintptr_t Object = 0; std::uint32_t Handle = 0;
    };
    std::map<std::uint32_t, CapturedMotion> capturedMotion;
    std::size_t motionCursor = 0;

    // Spawned actors have no authored key; object+30 is their *type*, shared by
    // every member of a pack. The host names each instance and the client pairs
    // those names with its own actors of the same type and rig.
    struct Candidate { std::uint32_t Index = 0, Handle = 0, TypeKey = 0, RigKey = 0; bool Animated = false; };
    struct SpawnedActor { std::uint32_t Handle = 0, Space = 0; uintptr_t Object = 0; ULONGLONG LastWanted = 0; };
    std::vector<Candidate> candidates, scanningCandidates;
    std::map<std::uint32_t, std::uint32_t> pairs;            // host key -> local handle
    std::map<std::uint32_t, ULONGLONG> missingSince, deadSince;
    std::map<std::uint32_t, SpawnedActor> spawned;           // host key -> actor this mod created
    std::map<std::uint32_t, ULONGLONG> blockedTypes;
    unsigned censusCount = 0, pairedCount = 0, spawnedTotal = 0, actionsSent = 0, actionsApplied = 0;
    ULONGLONG nextPairing = 0, nextSpawn = 0;
    constexpr double kSpawnRange = 6000.0, kReplaceRange = 3000.0;
    constexpr std::size_t kMaxSpawned = 24, kMaxBodies = 64;
    constexpr ULONGLONG kMissingBeforeSpawnMs = 3000;

    std::uint32_t InstanceKey(std::uint32_t type, std::uint32_t handle)
    {
        std::uint32_t hash = 2166136261u;
        for (const auto value : {type, handle})
            for (unsigned shift = 0; shift < 32; shift += 8) hash = (hash ^ ((value >> shift) & 0xFF)) * 16777619u;
        return hash ? hash : 1u;
    }

    double DistanceSquared(const NetworkManager::Vec3& a, const NetworkManager::Vec3& b)
    {
        const double x = double(a.X) - b.X, y = double(a.Y) - b.Y, z = double(a.Z) - b.Z;
        return x*x + y*y + z*z;
    }

    // currentSpace is zero when the world is unloading: the engine owns that
    // teardown and the handles are only forgotten here.
    void ClearInstances(std::uint32_t currentSpace)
    {
        for (const auto& entry : spawned)
            if (currentSpace && entry.second.Space == currentSpace)
                EngineRuntime::DestroyActor(entry.second.Handle, entry.second.Object);
        spawned.clear(); candidates.clear(); scanningCandidates.clear(); pairs.clear();
        missingSince.clear(); deadSince.clear(); blockedTypes.clear();
        censusCount = 0; nextPairing = nextSpawn = 0;
    }

    void ReleaseActor(std::uint32_t handle)
    {
        MotionReplication::ReleaseWorldActor(handle);
        std::lock_guard<std::mutex> lock(renderLeaseMutex);
        for (auto it = renderLeases.begin(); it != renderLeases.end();)
            if (it->second.Handle == handle) it = renderLeases.erase(it); else ++it;
    }

    void SelectHostActors(const std::vector<NetworkManager::WorldActorObservation>& actors, std::uint32_t space)
    {
        if (bindings.size() <= AmalurNet::MaxWorldActors) return;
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
        struct Candidate { std::uint32_t Key; bool HasVitals, Animated; double Distance; };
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
            ranked.push_back({actor.EntityKey, actor.MaxHealth != 0, found->second.Animated, nearest});
        }
        std::partial_sort(ranked.begin(), ranked.begin()+AmalurNet::MaxWorldActors, ranked.end(),
            [](const Candidate& left, const Candidate& right) {
                if (left.HasVitals != right.HasVitals) return left.HasVitals;
                if (left.Animated != right.Animated) return left.Animated;
                if (left.Distance != right.Distance) return left.Distance < right.Distance;
                return left.Key < right.Key;
            });
        for (auto it = ranked.begin()+AmalurNet::MaxWorldActors; it != ranked.end(); ++it) bindings.erase(it->Key);
    }

    // Census the live registry independently of the authored resource table.
    // Runtime handles are process-local and are only used in local diagnostics.
    void ReportUntrackedActors(std::uint32_t space, std::uint32_t localSpace,
        std::uint32_t join, NetworkManager::Mode mode, uintptr_t owner,
        const std::set<std::uint32_t>& excluded, ULONGLONG now)
    {
        static std::uint32_t lastSpace = 0, lastJoin = 0, slot = 0;
        static auto lastMode = NetworkManager::Mode::Offline;
        static uintptr_t lastOwner = 0;
        static ULONGLONG nextSweep = 0;
        static unsigned untracked = 0;
        if (space != lastSpace || join != lastJoin || mode != lastMode || owner != lastOwner)
        {
            lastSpace = space; lastJoin = join; lastMode = mode; lastOwner = owner;
            slot = 0; untracked = 0; nextSweep = 0;
        }
        if (now < nextSweep) return;
        const auto count = EngineRuntime::GetRuntimeActorSlotCount();
        if (!count) return;
        const auto start = std::chrono::steady_clock::now();
        for (unsigned checked = 0; slot < count && checked < 128; ++slot, ++checked)
        {
            if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(1)) break;
            const auto handle = EngineRuntime::GetRuntimeActorHandleAt(slot);
            if (!handle || excluded.count(handle) || censusHandles.count(handle)) continue;
            const auto object = EngineRuntime::ResolveActorHandle(handle);
            if (!EngineRuntime::IsActiveObject(object)) continue;
            if (EngineRuntime::GetActorDefinitionHandle(object) != localSpace) continue;
            const auto transform = EngineRuntime::GetComponent(object, 6, true);
            if (!transform || !EngineRuntime::GetComponent(object, 7, true) ||
                !MotionReplication::HasWorldController(object)) continue;
            ++untracked;
            if (untracked > 32) continue;
            NetworkManager::Vec3 position{};
            if (!EngineRuntime::Read(transform + 0x24, position)) continue;
            std::uint32_t health = 0, maximum = 0;
            EngineRuntime::GetActorHealth(object, health, maximum);
            Logger::WriteFormat(Logger::Level::Debug,
                "World actor outside persistent census space=%08X localHandle=%08X xyz=%.1f,%.1f,%.1f hp=%u/%u",
                space, handle, position.X, position.Y, position.Z, health, maximum);
        }
        if (slot < count) return;
        Logger::WriteFormat(Logger::Level::Debug, "World registry space=%08X authored=%u untrackedAnimated=%u",
            space, static_cast<unsigned>(censusHandles.size()), untracked);
        slot = 0; untracked = 0; nextSweep = now + 5000;
    }

    bool ReadActor(const Binding& binding, std::uint32_t key, std::uint32_t localSpace,
        const std::set<std::uint32_t>& excluded, uintptr_t& object, uintptr_t& transform)
    {
        std::uint32_t currentKey = 0, handle = 0, actorSpace = 0;
        if (binding.NamedRuntimeActor)
            handle = EngineRuntime::GetRuntimeActorHandleAt(binding.Index);
        else if (!EngineRuntime::GetPersistentActorAt(binding.Index, currentKey, handle) || currentKey != key)
            return false;
        if (!handle || handle != binding.Handle || excluded.count(handle)) return false;
        object = EngineRuntime::ResolveActorHandle(handle);
        if (!object || !EngineRuntime::IsActiveObject(object) ||
            !EngineRuntime::Read(object + 0xEC, actorSpace) || actorSpace != localSpace) return false;
        if (binding.NamedRuntimeActor && (!EngineRuntime::Read(object + 0x30, currentKey) || currentKey != (binding.TypeKey ? binding.TypeKey : key) ||
            MotionReplication::WorldRigKey(object) != binding.RigKey)) return false;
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

    void BindInstance(std::uint32_t key, const Candidate& candidate)
    {
        pairs[key] = candidate.Handle;
        bindings[key] = {candidate.Index, candidate.Handle, candidate.Animated, true, candidate.RigKey, candidate.TypeKey};
    }

    // Client: pair every host instance with one local actor, create creatures
    // that only exist on the host, and retire ones the host no longer has.
    void PairInstances(const std::vector<NetworkManager::WorldActorObservation>& host, std::uint32_t space,
        std::uint32_t localSpace, const std::set<std::uint32_t>& excluded, ULONGLONG now)
    {
        std::map<std::uint32_t, const NetworkManager::WorldActorObservation*> wanted;
        for (const auto& actor : host)
            if (actor.TypeKey && actor.SpaceKey == space && now - actor.ReceivedAtMs <= 1500) wanted[actor.EntityKey] = &actor;

        struct Local { const Candidate* Source; NetworkManager::Vec3 Position; bool Dead, Ours, Used; };
        std::map<std::uint32_t, Local> locals;
        for (auto& candidate : candidates)
        {
            std::uint32_t type = 0, actorSpace = 0, health = 0, maximum = 0;
            const auto object = EngineRuntime::ResolveActorHandle(candidate.Handle);
            if (excluded.count(candidate.Handle) || !object || !EngineRuntime::IsActiveObject(object) ||
                !EngineRuntime::Read(object + 0x30, type) || type != candidate.TypeKey ||
                !EngineRuntime::Read(object + 0xEC, actorSpace) || actorSpace != localSpace ||
                !EngineRuntime::GetActorHealth(object, health, maximum)) continue;
            if (!candidate.RigKey) candidate.RigKey = MotionReplication::WorldRigKey(object); // still streaming in
            candidate.Animated = MotionReplication::HasWorldController(object);
            const auto transform = EngineRuntime::GetComponent(object, 6, true);
            Local local{&candidate, {}, health == 0, false, false};
            if (!candidate.RigKey || !transform || !EngineRuntime::Read(transform + 0x24, local.Position)) continue;
            for (const auto& entry : spawned) local.Ours |= entry.second.Handle == candidate.Handle;
            locals[candidate.Handle] = local;
        }

        for (auto it = pairs.begin(); it != pairs.end();)
        {
            const auto actor = wanted.find(it->first);
            const auto local = locals.find(it->second);
            bool keep = actor != wanted.end() && local != locals.end() &&
                local->second.Source->TypeKey == actor->second->TypeKey && local->second.Source->RigKey == actor->second->RuntimeRigKey;
            if (keep && local->second.Dead && actor->second->Health)
            {
                // Normally our kill on its way to the host. If the host never
                // agrees, this corpse is not its actor any more.
                auto& since = deadSince[it->first];
                if (!since) since = now;
                keep = now - since <= 6000;
            }
            else deadSince.erase(it->first);
            if (keep) { local->second.Used = true; BindInstance(it->first, *local->second.Source); ++it; continue; }
            deadSince.erase(it->first); bindings.erase(it->first); it = pairs.erase(it);
        }

        struct Edge { bool HostDead, Ours; double Distance; std::uint32_t Key, Handle; };
        std::vector<Edge> edges;
        for (const auto& actor : wanted)
        {
            if (pairs.count(actor.first)) continue;
            for (const auto& local : locals)
                if (!local.second.Used && local.second.Source->TypeKey == actor.second->TypeKey &&
                    local.second.Source->RigKey == actor.second->RuntimeRigKey && !(local.second.Dead && actor.second->Health))
                    edges.push_back({!actor.second->Health, local.second.Ours,
                        DistanceSquared(local.second.Position, actor.second->Position), actor.first, local.first});
        }
        std::sort(edges.begin(), edges.end(), [](const Edge& a, const Edge& b) {
            if (a.HostDead != b.HostDead) return !a.HostDead;
            if (a.Ours != b.Ours) return !a.Ours;
            if (a.Distance != b.Distance) return a.Distance < b.Distance;
            return a.Key != b.Key ? a.Key < b.Key : a.Handle < b.Handle;
        });
        for (const auto& edge : edges)
        {
            auto& local = locals[edge.Handle];
            if (local.Used || pairs.count(edge.Key)) continue;
            local.Used = true; BindInstance(edge.Key, *local.Source);
        }

        // The game may load its own copy after ours was created. Keep the
        // native one, which its scripts know about, and retire the stand-in.
        for (auto& pair : pairs)
        {
            const auto ours = spawned.find(pair.first);
            if (ours == spawned.end() || ours->second.Handle != pair.second) continue;
            const auto& actor = *wanted[pair.first];
            for (auto& local : locals)
            {
                if (local.second.Used || local.second.Ours || local.second.Dead ||
                    local.second.Source->TypeKey != actor.TypeKey || local.second.Source->RigKey != actor.RuntimeRigKey ||
                    DistanceSquared(local.second.Position, actor.Position) > kReplaceRange * kReplaceRange) continue;
                if (!EngineRuntime::DestroyActor(ours->second.Handle, ours->second.Object)) break;
                spawned.erase(ours); local.second.Used = true;
                BindInstance(pair.first, *local.second.Source);
                break;
            }
        }

        for (auto it = spawned.begin(); it != spawned.end();)
        {
            auto& actor = it->second;
            if (wanted.count(it->first)) actor.LastWanted = now;
            const bool gone = EngineRuntime::ResolveActorHandle(actor.Handle) != actor.Object;
            if (gone || (now - actor.LastWanted > 3000 && EngineRuntime::DestroyActor(actor.Handle, actor.Object))) it = spawned.erase(it);
            else ++it;
        }

        for (auto it = missingSince.begin(); it != missingSince.end();)
            if (!wanted.count(it->first) || pairs.count(it->first)) it = missingSince.erase(it); else ++it;
        const auto player = PositionTracker::GetPosition();
        const NetworkManager::Vec3 origin{player.X, player.Y, player.Z};
        const bool allowed = censusCount >= 2 && Config::Get().SpawnMissingEnemies;
        // Bodies wait for their loot and must not keep new enemies out.
        std::size_t living = 0;
        for (const auto& entry : spawned)
        {
            std::uint32_t health = 0, maximum = 0;
            const auto object = EngineRuntime::ResolveActorHandle(entry.second.Handle);
            if (object && EngineRuntime::GetActorHealth(object, health, maximum) && health) ++living;
        }
        for (const auto& entry : wanted)
        {
            const auto& actor = *entry.second;
            if (pairs.count(entry.first) || spawned.count(entry.first) || !actor.Creature || !actor.Health) continue;
            auto& since = missingSince[entry.first];
            if (!since) since = now;
            const auto blocked = blockedTypes.find(actor.TypeKey);
            if (!allowed || now - since < kMissingBeforeSpawnMs || now < nextSpawn || living >= kMaxSpawned || spawned.size() >= kMaxBodies ||
                (blocked != blockedTypes.end() && now < blocked->second) ||
                DistanceSquared(origin, actor.Position) > kSpawnRange * kSpawnRange) continue;
            nextSpawn = now + 500; // creation can load assets: one at a time
            const float position[3]{actor.Position.X, actor.Position.Y, actor.Position.Z};
            std::uint32_t handle = 0;
            const bool created = EngineRuntime::SpawnActor(actor.TypeKey, position, PositionTracker::GetObjectHandle(), handle);
            Logger::WriteFormat(created ? Logger::Level::Info : Logger::Level::Warning,
                "Host-only creature type=%08X key=%08X %s handle=%08X", actor.TypeKey, entry.first,
                created ? "created" : "could not be created", handle);
            if (!created) { blockedTypes[actor.TypeKey] = now + 60000; continue; }
            ++spawnedTotal;
            spawned[entry.first] = {handle, space, EngineRuntime::ResolveActorHandle(handle), now};
            candidates.push_back({handle & 0xFFFFu, handle, actor.TypeKey, 0, false});
        }
        pairedCount = static_cast<unsigned>(pairs.size());
    }

    // A party kill counts for everyone who is part of the fight: the player who
    // did not land the last blow is credited too when an enemy dies nearby.
    std::uint32_t KillCredit(uintptr_t object)
    {
        constexpr double kShareRange = 4000.0;
        const auto local = PositionTracker::GetObjectHandle();
        const auto transform = EngineRuntime::GetComponent(object, 6, true);
        NetworkManager::Vec3 at{};
        const auto here = PositionTracker::GetPosition();
        return local && transform && EngineRuntime::Read(transform + 0x24, at) &&
            DistanceSquared(at, {here.X, here.Y, here.Z}) <= kShareRange * kShareRange &&
            EngineRuntime::GetActorRelation(object, local) == 0 ? local : 0;
    }

    // The game awards experience only from a local killing blow, so a death this
    // mod applies pays nothing. The HUD script collects the same value instead.
    std::mutex experienceMutex;
    std::deque<std::uint32_t> sharedExperience;
    bool ApplySharedDeath(std::uint32_t handle, uintptr_t object)
    {
        std::uint32_t health = 0, maximum = 0;
        const bool alive = EngineRuntime::GetActorHealth(object, health, maximum) && health;
        const auto credit = KillCredit(object);
        const auto experience = alive && credit ? EngineRuntime::GetActorExperience(handle, credit) : 0;
        if (!EngineRuntime::ApplyActorDeath(handle, object, credit)) return false;
        if (experience)
        {
            std::lock_guard<std::mutex> lock(experienceMutex);
            if (sharedExperience.size() < 64) sharedExperience.push_back(experience);
        }
        return true;
    }

    // Host: carry out what clients did to their copies of our actors.
    void ApplyClientActions(std::uint32_t space, std::uint32_t localSpace, const std::set<std::uint32_t>& excluded)
    {
        std::vector<NetworkManager::WorldAction> actions;
        NetworkManager::PopWorldActions(actions);
        for (const auto& action : actions)
        {
            const auto binding = bindings.find(action.EntityKey);
            uintptr_t object = 0, transform = 0;
            if (action.SpaceKey != space || binding == bindings.end() ||
                !ReadActor(binding->second, action.EntityKey, localSpace, excluded, object, transform)) continue;
            const auto handle = binding->second.Handle;
            bool applied = false;
            if (action.Kind == AmalurNet::WorldActionKind::Gateway)
                applied = !binding->second.NamedRuntimeActor && EngineRuntime::SetGatewayOpen(handle, object, action.Flag);
            else
            {
                std::uint32_t health = 0, maximum = 0;
                if (!EngineRuntime::GetActorHealth(object, health, maximum) || !health) continue;
                applied = action.Flag || action.Amount >= health
                    ? ApplySharedDeath(handle, object)
                    : EngineRuntime::ApplyLivingActorHealth(handle, object, health - action.Amount, maximum);
            }
            if (applied) ++actionsApplied;
            nextCapture = 0; // answer with fresh state, not the next 100 ms sample
        }
    }

    // Client: turn a local change to a host-owned actor into a request.
    // A script can turn an actor hostile (or friendly) on the host only. The
    // client must agree or its hits, targeting and combat state do not count.
    void ApplyFactions(Pose& pose, const NetworkManager::WorldActorObservation& actor, uintptr_t object)
    {
        if (!actor.HasFactions || pose.FactionSequence == actor.Sequence) return;
        pose.FactionSequence = actor.Sequence;
        std::uint32_t local[EngineRuntime::kMaxFactions]{}; unsigned count = 0;
        if (!EngineRuntime::GetActorFactions(object, local, count) ||
            (count == actor.FactionCount && std::equal(local, local + count, actor.Factions))) return;
        const bool applied = EngineRuntime::SetActorFactions(pose.Handle, object, actor.Factions, actor.FactionCount);
        Logger::WriteFormat(Logger::Level::Debug, "World actor %08X factions %u->%u applied=%d", actor.EntityKey, count, actor.FactionCount, applied);
    }

    // The host regenerates its own creatures; doing it here too fights every
    // health update. The native rate is put back when we stop following.
    void PauseRegeneration(const Pose& pose, uintptr_t object)
    {
        std::int32_t previous = 0;
        if (EngineRuntime::ExchangeActorRegeneration(object, 0, previous) && previous)
            pausedRegeneration[pose.Handle] = {object, previous};
    }

    void RestoreRegeneration(bool worldLoaded)
    {
        for (auto it = pausedRegeneration.begin(); it != pausedRegeneration.end();)
        {
            const bool followed = std::any_of(poses.begin(), poses.end(), [&](const auto& pose) { return pose.second.Handle == it->first; });
            if (followed) { ++it; continue; }
            std::int32_t previous = 0;
            if (worldLoaded && EngineRuntime::ResolveActorHandle(it->first) == it->second.first)
                EngineRuntime::ExchangeActorRegeneration(it->second.first, it->second.second, previous);
            it = pausedRegeneration.erase(it);
        }
    }

    void ReportLocalChanges(Pose& pose, const NetworkManager::WorldActorObservation& actor, uintptr_t object, ULONGLONG now)
    {
        std::uint32_t health = 0, maximum = 0;
        if (actor.MaxHealth && EngineRuntime::GetActorHealth(object, health, maximum) && maximum)
        {
            if (pose.HasLocalHealth && health < pose.LocalHealth && actor.Health)
            {
                const auto scaled = (std::uint64_t(pose.LocalHealth - health) * actor.MaxHealth + maximum / 2) / maximum;
                NetworkManager::WorldAction action{AmalurNet::WorldActionKind::Damage, actor.SpaceKey, actor.EntityKey,
                    static_cast<std::uint32_t>((std::max)(scaled, std::uint64_t(1))), health == 0};
                // On contention keep the baseline and report the total next frame.
                if (NetworkManager::ReportWorldAction(action))
                { ++actionsSent; pose.LocalHealth = health; pose.HealthHold = now + 1000; }
            }
            else { pose.HasLocalHealth = true; pose.LocalHealth = health; }
        }
        else pose.HasLocalHealth = false;

        bool open = false;
        if (actor.Gateway == AmalurNet::GatewayState::Unknown || !EngineRuntime::ReadGatewayOpen(object, open)) pose.HasLocalGate = false;
        else if (pose.HasLocalGate && open != pose.LocalGateOpen)
        {
            const bool hostOpen = actor.Gateway == AmalurNet::GatewayState::Open;
            if (open == hostOpen || NetworkManager::ReportWorldAction({AmalurNet::WorldActionKind::Gateway, actor.SpaceKey, actor.EntityKey, 0, open}))
            {
                pose.LocalGateOpen = open;
                if (open != hostOpen) { ++actionsSent; pose.GateHold = now + 1500; }
            }
        }
    }

#ifdef AMALUR_TEST_HOOKS
    // Scripted two-instance scenario (tests/run_game_test.py). Never in a release.
    void RunScenario(NetworkManager::Mode mode, std::uint32_t space, std::uint32_t localSpace,
        const std::set<std::uint32_t>& excluded, ULONGLONG now)
    {
        static ULONGLONG begin = 0, nextDump = 0;
        static unsigned step = 0;
        static std::uint32_t first = 0, second = 0;
        // Fast traces: both characters at 10 Hz, every health change at once.
        static ULONGLONG nextTrack = 0;
        const auto clipText = [](uintptr_t object) {
            AmalurNet::WorldMotionState motion{}; std::string clips;
            if (MotionReplication::CaptureWorldActor(object, motion))
                for (unsigned i = 0; i < motion.Count; ++i)
                    clips += std::to_string(motion.Tracks[i].Animation.Track) + ":" + std::to_string(motion.Tracks[i].Hash) + ",";
            return clips;
        };
        if (TestRecorder::Recording) return;
        if (now >= nextTrack)
        {
            nextTrack = now + 100;
            const auto track = [&](std::uint32_t player, uintptr_t object, bool remote) {
                const auto location = object ? EngineRuntime::GetComponent(object, 6, true) : 0;
                NetworkManager::Vec3 at{}; float rotation[4]{}; std::uint32_t health = 0, maximum = 0;
                if (!location || !EngineRuntime::Read(location + 0x24, at)) return;
                EngineRuntime::ReadBytes(location + 0x34, rotation, sizeof(rotation)); EngineRuntime::GetActorHealth(object, health, maximum);
                Logger::WriteFormat(Logger::Level::Debug, "TRACK t=%llu player=%u remote=%d hp=%u/%u xyz=%.1f,%.1f,%.1f rot=%.3f,%.3f clips=%s",
                    now, player, remote, health, maximum, at.X, at.Y, at.Z, rotation[2], rotation[3], clipText(object).c_str());
            };
            track(NetworkManager::GetLocalPlayerId(), PositionTracker::GetRuntimeObject(), false);
            for (const auto id : RemotePlayerManager::GetActiveProxyPlayerIds())
                track(id, EngineRuntime::ResolveActorHandle(RemotePlayerManager::GetProxyDiagnostics(id).ObjectHandle), true);
        }
        static std::map<std::uint32_t, std::uint32_t> lastHealth;
        for (const auto& entry : bindings)
        {
            std::uint32_t health = 0, maximum = 0;
            const auto object = EngineRuntime::ResolveActorHandle(entry.second.Handle);
            if (!object || !EngineRuntime::GetActorHealth(object, health, maximum)) continue;
            const auto old = lastHealth.find(entry.first);
            if (old != lastHealth.end() && old->second != health)
                Logger::WriteFormat(Logger::Level::Debug, "HPEV t=%llu key=%08X handle=%08X type=%08X %u->%u/%u", now, entry.first, entry.second.Handle, entry.second.TypeKey, old->second, health, maximum);
            lastHealth[entry.first] = health;
        }
        if (now >= nextDump)
        {
            nextDump = now + 1000;
            for (const auto& entry : bindings)
            {
                uintptr_t object = 0, transform = 0;
                if (!ReadActor(entry.second, entry.first, localSpace, excluded, object, transform)) continue;
                NetworkManager::Vec3 at{}; std::uint32_t health = 0, maximum = 0; bool open = false;
                EngineRuntime::Read(transform + 0x24, at); EngineRuntime::GetActorHealth(object, health, maximum);
                const bool gate = EngineRuntime::ReadGatewayOpen(object, open);
                AmalurNet::WorldMotionState motion{}; std::string clips;
                if (entry.second.Animated && MotionReplication::CaptureWorldActor(object, motion))
                    for (unsigned i = 0; i < motion.Count; ++i)
                        clips += std::to_string(motion.Tracks[i].Animation.Track) + ":" + std::to_string(motion.Tracks[i].Hash) + ",";
                Logger::WriteFormat(Logger::Level::Debug, "STATE t=%llu key=%08X type=%08X hp=%u/%u gate=%d xyz=%.1f,%.1f,%.1f clips=%s",
                    now, entry.first, entry.second.TypeKey, health, maximum, gate ? int(open) : -1, at.X, at.Y, at.Z, clips.c_str());
            }
        }
        static const bool scripted = GetEnvironmentVariableA("AMALURCOOP_TEST_SCENARIO", nullptr, 0) != 0;
        if (!scripted) return;
        const auto peers = NetworkManager::GetPeers();
        if (!begin)
        {
            for (const auto& peer : peers)
                if (peer.HasSnapshot && peer.HasTransform && peer.Snapshot.SpaceKey == space && peer.Snapshot.DefinitionHandle) begin = now;
            return;
        }
        const auto elapsed = now - begin;
        if (mode == NetworkManager::Mode::Host)
        {
            const auto spawn = [&](float offset) {
                std::uint32_t handle = 0;
                for (const auto& entry : bindings)
                {
                    uintptr_t object = 0, transform = 0; std::uint32_t health = 0, maximum = 0;
                    if (!entry.second.TypeKey || !ReadActor(entry.second, entry.first, localSpace, excluded, object, transform) ||
                        !EngineRuntime::GetActorHealth(object, health, maximum) || !health || !EngineRuntime::GetComponent(object, 14, false)) continue;
                    const auto player = PositionTracker::GetPosition();
                    const float at[3]{player.X + offset, player.Y + 200, player.Z};
                    const bool ok = EngineRuntime::SpawnActor(entry.second.TypeKey, at, PositionTracker::GetObjectHandle(), handle);
                    Logger::WriteFormat(Logger::Level::Info, "SCENARIO host spawn type=%08X ok=%d handle=%08X", entry.second.TypeKey, ok, handle);
                    if (ok) break;
                }
                return handle;
            };
            if (step == 0 && elapsed > 6000) { first = spawn(300); step = 1; }
            if (step == 1 && elapsed > 7000) { second = spawn(600); step = 2; }
            if (step == 2 && elapsed > 28000)
            {
                Logger::WriteFormat(Logger::Level::Info, "SCENARIO host removes second=%d",
                    EngineRuntime::DestroyActor(second, EngineRuntime::ResolveActorHandle(second)));
                step = 3;
            }
            return;
        }
        if (mode != NetworkManager::Mode::Client || spawned.empty()) return;
        // Hit, then kill, the first creature the host made.
        static ULONGLONG paired = 0;
        static std::uint32_t victim = 0;
        if (!victim) for (const auto& entry : spawned) if (pairs.count(entry.first)) { victim = entry.first; paired = now; break; }
        const auto binding = bindings.find(victim);
        uintptr_t object = 0, transform = 0; std::uint32_t health = 0, maximum = 0;
        if (!victim || binding == bindings.end() || !ReadActor(binding->second, victim, localSpace, excluded, object, transform) ||
            !EngineRuntime::GetActorHealth(object, health, maximum) || !health) return;
        if (step == 0 && now - paired > 4000)
        {
            const auto left = (std::max)(1u, health - (std::max)(1u, maximum / 4));
            Logger::WriteFormat(Logger::Level::Info, "SCENARIO client hit key=%08X %u->%u ok=%d", victim, health, left,
                EngineRuntime::ApplyLivingActorHealth(binding->second.Handle, object, left, maximum));
            step = 1;
        }
        if (step == 1 && now - paired > 8000)
        {
            Logger::WriteFormat(Logger::Level::Info, "SCENARIO client kill key=%08X from=%u ok=%d", victim, health,
                EngineRuntime::ApplyActorDeath(binding->second.Handle, object, 0));
            step = 2;
        }
    }
#endif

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
#ifdef AMALUR_TEST_HOOKS
        RunScenario(mode, space, localSpace, excluded, now);
#endif
        if (mode == NetworkManager::Mode::Host) ApplyClientActions(space, localSpace, excluded);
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
                bool open = false;
                if (!entry.second.NamedRuntimeActor && EngineRuntime::ReadGatewayOpen(object, open))
                    actor.Gateway = open ? AmalurNet::GatewayState::Open : AmalurNet::GatewayState::Closed;
                actor.NamedRuntimeActor = entry.second.NamedRuntimeActor;
                actor.RuntimeRigKey = entry.second.RigKey;
                actor.TypeKey = entry.second.TypeKey;
                actor.Creature = entry.second.TypeKey && EngineRuntime::GetComponent(object, 14, false) != 0;
                if (!EngineRuntime::Read(transform + 0x24, actor.Position) || !std::isfinite(actor.Position.X) || !std::isfinite(actor.Position.Y) || !std::isfinite(actor.Position.Z)) continue;
                actor.CapturedUs = MotionBuffer::Now();
                actor.HasRotation = EngineRuntime::ReadBytes(transform + 0x34, actor.Rotation, sizeof(actor.Rotation));
                EngineRuntime::GetActorHealth(object, actor.Health, actor.MaxHealth);
                static_assert(AmalurNet::MaxWorldFactions == EngineRuntime::kMaxFactions);
                actor.HasFactions = actor.MaxHealth && EngineRuntime::GetActorFactions(object, actor.Factions, actor.FactionCount);
                if (!actor.HasFactions) { actor.FactionCount = 0; std::memset(actor.Factions, 0, sizeof(actor.Factions)); }
                const auto motion = capturedMotion.find(entry.first);
                if (motion != capturedMotion.end() && motion->second.Object == object &&
                    motion->second.Handle == entry.second.Handle) actor.Motion = motion->second.State;
                if (actor.NamedRuntimeActor && !actor.MaxHealth && (actor.TypeKey || EngineRuntime::GetComponent(object, 1, false))) continue;
                current.push_back(actor);
            }
            NetworkManager::PublishWorldActors(current);
        }
        if (mode != NetworkManager::Mode::Client) return;
        std::vector<NetworkManager::WorldActorObservation> host;
        if (!NetworkManager::GetHostWorldActors(host)) return; // contention is not a disconnect
        // Sample after copying the roster. The receive worker can run during Pump.
        now = GetTickCount64();
        if (host.empty()) { PairInstances(host, space, localSpace, excluded, now); poses.clear(); RestoreRegeneration(true); ClearRenderLeases(); retryAfter.clear(); MotionReplication::ClearWorldActors(); return; }
        if (now >= nextPairing)
        {
            nextPairing = now + 100;
            PairInstances(host, space, localSpace, excluded, now);
        }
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
            std::uint32_t hp = 0, maxHp = 0;
            if (actor.NamedRuntimeActor != binding->second.NamedRuntimeActor || actor.RuntimeRigKey != binding->second.RigKey ||
                !ReadActor(binding->second, actor.EntityKey, localSpace, excluded, object, transform) ||
                (actor.NamedRuntimeActor && (actor.MaxHealth
                    ? !EngineRuntime::GetActorHealth(object, hp, maxHp)
                    : EngineRuntime::GetComponent(object, 1, false) != 0)))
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
                pose.HasGatewaySequence = false;
                pose.HasHealthSequence = false;
                pose.DeathRequested = false;
                pose.HasLocalHealth = pose.HasLocalGate = false;
                pose.HealthHold = pose.GateHold = 0;
                pose.Motion.Clear();
                // First authoritative sample must align the worlds immediately;
                // interpolating from independent client AI leaves a visible join gap.
                pose.Position = actor.Position;
                if (actor.HasRotation) std::memcpy(pose.Rotation, actor.Rotation, sizeof(pose.Rotation));
                else if (!EngineRuntime::ReadBytes(transform + 0x34, pose.Rotation, sizeof(pose.Rotation))) continue;
                pose.Handle = binding->second.Handle; pose.Object = object; pose.Time = now;
            }
            MotionBuffer::Pose sample{ { actor.Position.X, actor.Position.Y, actor.Position.Z } }, shown{};
            sample.HasRotation = actor.HasRotation;
            std::memcpy(sample.Rotation, actor.Rotation, sizeof(sample.Rotation));
            pose.Motion.Push(actor.CapturedUs, actor.ArrivedUs, sample);
            pose.Motion.Get(MotionBuffer::Now(), shown);
            pose.Position = { shown.Position[0], shown.Position[1], shown.Position[2] };
            if (shown.HasRotation) std::memcpy(pose.Rotation, shown.Rotation, sizeof(pose.Rotation));
            pose.Time = now;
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
            // Following the host holds back the actor's own behavior and
            // movement. The game needs both to make it fall, so a dead actor is
            // left to the game: held, it stays standing with no health.
            std::uint32_t livingHealth = 0, livingMaximum = 0;
            const bool fallen = actor.MaxHealth && EngineRuntime::GetActorHealth(object, livingHealth, livingMaximum) && !livingHealth;
            if (fallen || (actor.MaxHealth && !actor.Health)) ReleaseActor(binding->second.Handle);
            if (!fallen && (delta >= 0.05f || rotationDelta >= 0.0001f))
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
            const bool following = !fallen && !(actor.MaxHealth && !actor.Health);
            if (rendering && following)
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
            if (!following) {}
            else if (MotionReplication::ApplyWorldActor(object, binding->second.Handle, localSpace, actor.Motion, actor.ReceivedAtMs)) ++motionApplied;
            else if (actor.Motion.Count) ++motionFailed;
            ApplyFactions(pose, actor, object);
            if (actor.MaxHealth) PauseRegeneration(pose, object);
            ReportLocalChanges(pose, actor, object, now);
            if (actor.Gateway != AmalurNet::GatewayState::Unknown && !binding->second.NamedRuntimeActor && now >= pose.GateHold &&
                (!pose.HasGatewaySequence || pose.GatewaySequence != actor.Sequence))
            {
                pose.HasGatewaySequence = true;
                pose.GatewaySequence = actor.Sequence;
                EngineRuntime::SetGatewayOpen(binding->second.Handle, object, actor.Gateway == AmalurNet::GatewayState::Open);
                pose.HasLocalGate = EngineRuntime::ReadGatewayOpen(object, pose.LocalGateOpen);
            }
            // While our own hit is in flight the host's older value must not heal
            // the enemy back up. Further host damage still applies.
            std::uint32_t localHealth = 0, localMaximum = 0;
            const bool stale = now < pose.HealthHold && actor.Health &&
                EngineRuntime::GetActorHealth(object, localHealth, localMaximum) &&
                EngineRuntime::ScaleLivingHealth(actor.Health, actor.MaxHealth, localMaximum) >= localHealth;
            if (actor.MaxHealth && !stale && (!pose.HasHealthSequence || pose.HealthSequence != actor.Sequence))
            {
                pose.HasHealthSequence = true; pose.HealthSequence = actor.Sequence;
                // ReadActor excluded local/remote players and revalidated the
                // persistent binding. Run health last: native notifications
                // can invalidate components. Retry only with another snapshot.
                if (actor.Health)
                {
                    pose.DeathRequested = false;
                    if (EngineRuntime::ApplyLivingActorHealth(binding->second.Handle, object, actor.Health, actor.MaxHealth)) ++healthMatched;
                    else ++healthDeferred;
                }
                else if (!pose.DeathRequested)
                {
                    pose.DeathRequested = true;
                    if (ApplySharedDeath(binding->second.Handle, object)) ++healthMatched;
                    else ++healthDeferred;
                }
                // Our own correction is the new baseline, never a local hit.
                pose.HasLocalHealth = EngineRuntime::ResolveActorHandle(pose.Handle) == object &&
                    EngineRuntime::GetActorHealth(object, pose.LocalHealth, localMaximum);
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
        RestoreRegeneration(true);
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
        static std::uint32_t runtimeSlots = 0;
        static std::set<std::uint32_t> authoredHandles;
        static uintptr_t localOwner = 0;
        static std::uint32_t previousJoin = 0;
        static ULONGLONG nextScan = 0, nextReport = 0;
        static std::vector<NetworkManager::WorldActorObservation> actors;
        const auto now = GetTickCount64();
        const auto mode = NetworkManager::GetMode();
        const auto join = NetworkManager::GetJoinGeneration();
        const auto local = PositionTracker::GetRuntimeObject();
        const auto currentSpace = local ? EngineRuntime::GetActorSpaceKey(PositionTracker::GetObjectHandle()) : 0;
        const auto key = mode == NetworkManager::Mode::Offline || EngineRuntime::IsLoadingScreenUp() ? 0 : currentSpace;
        if (!key || !local)
        {
            space = cursor = scanCount = 0; scanTable = 0; localOwner = 0; actors.clear(); nextScan = 0;
            bindings.clear(); scanning.clear(); poses.clear(); RestoreRegeneration(currentSpace != 0); ClearRenderLeases(); retryAfter.clear(); duplicateKeys.clear(); nextCapture = 0; ClearInstances(currentSpace);
            MotionReplication::ClearWorldActors();
            capturedMotion.clear(); motionCursor = 0; censusHandles.clear();
            NetworkManager::PublishWorldActors({});
            return;
        }
        // Host/Join can replace a session while the same character stays in
        // the same space. Never carry client leases or a host census across it.
        if (space != key || previousMode != mode || localOwner != local || previousJoin != join)
        {
            space = key; cursor = 0; actors.clear(); nextScan = 0;
            bindings.clear(); scanning.clear(); poses.clear(); RestoreRegeneration(currentSpace != 0); ClearRenderLeases(); retryAfter.clear(); duplicateKeys.clear(); nextCapture = 0; ClearInstances(currentSpace);
            MotionReplication::ClearWorldActors();
            capturedMotion.clear(); motionCursor = 0; censusHandles.clear();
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
        { cursor = 0; actors.clear(); scanning.clear(); scanningCandidates.clear(); duplicateKeys.clear(); scanTable = table; scanCount = count; }
        std::set<std::uint32_t> excluded{PositionTracker::GetObjectHandle()};
        for (const auto id : RemotePlayerManager::GetActiveProxyPlayerIds())
            excluded.insert(RemotePlayerManager::GetProxyDiagnostics(id).ObjectHandle);
        UpdateActors(mode, space, localSpaceHandle, excluded, now);
        if (!censusHandles.empty())
            ReportUntrackedActors(space, localSpaceHandle, join, mode, local, excluded, now);
        if (now < nextScan) return;
        if (!cursor) { authoredHandles.clear(); runtimeSlots = EngineRuntime::GetRuntimeActorSlotCount(); }
        const auto endSlot = count + runtimeSlots;
        const auto start = Clock::now();
        // Limit both resource-slot reads and elapsed time; never scan the whole world
        // in one Present. Native AI takeover requires a successful motion replay.
        for (unsigned scanned = 0; cursor < endSlot && scanned < 128; ++scanned, ++cursor)
        {
            if (Clock::now() - start > std::chrono::milliseconds(1)) break;
            std::uint32_t handle = 0, entityKey = 0;
            const bool runtime = cursor >= count;
            const auto index = runtime ? cursor - count : cursor;
            if (runtime)
            {
                handle = EngineRuntime::GetRuntimeActorHandleAt(index);
                if (!handle || authoredHandles.count(handle)) continue;
            }
            else
            {
                if (!EngineRuntime::GetPersistentActorAt(index, entityKey, handle)) continue;
                authoredHandles.insert(handle);
            }
            if (excluded.count(handle)) continue;
            const auto object = EngineRuntime::ResolveActorHandle(handle);
            if (!object || !EngineRuntime::IsActiveObject(object)) continue;
            std::uint32_t actorSpace = 0;
            if (!EngineRuntime::Read(object + 0xEC, actorSpace) || actorSpace != localSpaceHandle) continue;
            const auto transform = EngineRuntime::GetComponent(object, 6, true);
            if (!transform || !EngineRuntime::GetComponent(object, 7, true)) continue;
            NetworkManager::WorldActorObservation actor{};
            if (runtime && (!EngineRuntime::Read(object + 0x30, entityKey) || !entityKey)) continue;
            // Carried and dropped items belong to whoever holds them. Matching two
            // players' swords by type would drag one onto the other character.
            if (runtime && EngineRuntime::GetComponent(object, 10, false)) continue;
            actor.SpaceKey = space; actor.EntityKey = entityKey;
            EngineRuntime::GetActorHealth(object, actor.Health, actor.MaxHealth);
            if (!EngineRuntime::Read(transform + 0x24, actor.Position) || !std::isfinite(actor.Position.X) || !std::isfinite(actor.Position.Y) || !std::isfinite(actor.Position.Z)) continue;
            if (runtime && !MotionReplication::HasWorldController(object)) continue;
            // Discard oversized censuses whole: truncation could hide duplicates.
            if (actors.size() >= 4096)
            {
                actors.clear(); scanning.clear(); scanningCandidates.clear(); duplicateKeys.clear(); bindings.clear(); poses.clear(); RestoreRegeneration(currentSpace != 0); ClearRenderLeases(); cursor = 0; nextScan = now + 2000;
                MotionReplication::ClearWorldActors();
                capturedMotion.clear(); motionCursor = 0; censusHandles.clear();
                NetworkManager::PublishWorldActors({}); return;
            }
            if (runtime && actor.MaxHealth)
            {
                const Candidate candidate{index, handle, entityKey, MotionReplication::WorldRigKey(object), true};
                if (mode == NetworkManager::Mode::Client) { scanningCandidates.push_back(candidate); continue; }
                actor.EntityKey = InstanceKey(entityKey, handle);
                if (!candidate.RigKey) continue;
                if (!scanning.emplace(actor.EntityKey, Binding{index, handle, true, true, candidate.RigKey, entityKey}).second)
                    duplicateKeys.insert(actor.EntityKey);
                actors.push_back(actor);
                continue;
            }
            const auto previous = scanning.find(entityKey);
            if (runtime && previous != scanning.end() && !previous->second.NamedRuntimeActor) continue;
            const auto rig = runtime ? MotionReplication::WorldRigKey(object) : 0u;
            if (runtime && !rig) { duplicateKeys.insert(entityKey); continue; }
            if (!scanning.emplace(entityKey, Binding{index, handle, MotionReplication::HasWorldController(object), runtime, rig}).second) duplicateKeys.insert(entityKey);
            actors.push_back(actor);
        }
        if (cursor < endSlot) return;
        censusHandles.clear();
        censusHandles = authoredHandles;
        for (auto duplicate : duplicateKeys) scanning.erase(duplicate);
        bindings.swap(scanning);
        if (mode == NetworkManager::Mode::Client)
        {
            candidates.swap(scanningCandidates); ++censusCount;
            // Pairs outlive a census; UpdateActors revalidates them before use.
            for (auto pair = pairs.begin(); pair != pairs.end();)
            {
                const auto found = std::find_if(candidates.begin(), candidates.end(),
                    [&](const Candidate& value) { return value.Handle == pair->second; });
                if (found == candidates.end()) { pair = pairs.erase(pair); continue; }
                if (found->RigKey) BindInstance(pair->first, *found);
                ++pair;
            }
            nextPairing = 0;
        }
        scanningCandidates.clear();
        if (mode == NetworkManager::Mode::Host) SelectHostActors(actors, space);
        scanning.clear(); duplicateKeys.clear();
        if (mode == NetworkManager::Mode::Client && now >= nextReport)
        {
            std::map<std::uint32_t, unsigned> keys;
            for (const auto& actor : actors) ++keys[actor.EntityKey];
            const auto host = NetworkManager::GetHostWorldActors();
            unsigned matched = 0, ambiguous = 0, healthSamples = 0, namedMatches = 0;
            for (const auto& actor : host)
            {
                if (actor.MaxHealth) ++healthSamples;
                const auto binding = bindings.find(actor.EntityKey);
                if (actor.NamedRuntimeActor && binding != bindings.end() && binding->second.NamedRuntimeActor &&
                    binding->second.RigKey == actor.RuntimeRigKey) ++namedMatches;
                const auto found = keys.find(actor.EntityKey);
                if (found == keys.end()) continue;
                if (found->second == 1) ++matched; else ++ambiguous;
            }
            Logger::WriteFormat(Logger::Level::Info,
                "World observation space=%08X local=%u host=%u uniqueMatches=%u namedRigMatches=%u ambiguous=%u health=%u applied=%u failed=%u renderCorrections=%u motionApplied=%u motionFailed=%u healthMatched=%u healthDeferred=%u instances=%u paired=%u created=%u actionsSent=%u",
                space, static_cast<unsigned>(actors.size()), static_cast<unsigned>(host.size()), matched, namedMatches, ambiguous, healthSamples, appliedCount, failedCount, renderCorrections.load(), motionApplied, motionFailed, healthMatched, healthDeferred,
                static_cast<unsigned>(candidates.size()), pairedCount, spawnedTotal, actionsSent);
            nextReport = now + 5000;
        }
        if (mode == NetworkManager::Mode::Host && now >= nextReport)
        {
            unsigned instances = 0;
            for (const auto& binding : bindings) instances += binding.second.TypeKey != 0;
            Logger::WriteFormat(Logger::Level::Info, "World host space=%08X bound=%u instances=%u clientActionsApplied=%u",
                space, static_cast<unsigned>(bindings.size()), instances, actionsApplied);
            nextReport = now + 5000;
        }
        actors.clear(); cursor = 0; nextScan = now + 500;
    }
    std::uint32_t TakeSharedExperience()
    {
        std::lock_guard<std::mutex> lock(experienceMutex);
        if (sharedExperience.empty()) return 0;
        const auto experience = sharedExperience.front();
        sharedExperience.pop_front();
        return experience;
    }
}
