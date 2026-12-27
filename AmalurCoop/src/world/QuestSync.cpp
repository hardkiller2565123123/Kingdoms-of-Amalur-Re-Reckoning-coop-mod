#include "world/QuestSync.h"
#include "engine/EngineRuntime.h"
#include "network/NetworkManager.h"
#include "player/PositionTracker.h"
#include "world/QuestFollow.h"
#include "core/Logger.h"
#include <Windows.h>
#include <algorithm>
#include <chrono>

namespace
{
    uintptr_t Manager()
    {
        uintptr_t world = 0;
        return EngineRuntime::Read(EngineRuntime::RuntimeAddress(0x019FE9C4), world) && world ? world + 0x80E4 : 0;
    }
    bool ReadLists(uintptr_t manager, std::vector<AmalurNet::QuestRecord>& handles, std::uint32_t& tracked)
    {
        handles.clear();
        if (!manager || !EngineRuntime::Read(manager + 0x13C, tracked)) return false;
        for (unsigned completed = 0; completed < 2; ++completed)
        {
            uintptr_t array = 0; std::uint32_t count = 0;
            const auto offset = completed ? 0xE8u : 0xB8u;
            if (!EngineRuntime::Read(manager + offset, array) || !EngineRuntime::Read(manager + offset + 4, count) ||
                count > AmalurNet::MaxQuestRecords - handles.size() || (count && !array)) return false;
            std::vector<std::uint32_t> list(count);
            if (count && !EngineRuntime::ReadBytes(array, list.data(), count * sizeof(list[0]))) return false;
            for (auto handle : list)
            {
                if (handle < 2 || handle > 65535) return false;
                handles.push_back({handle, completed ? 2u : 1u});
            }
        }
        return true;
    }
    std::uint32_t StableKey(uintptr_t manager, std::uint32_t handle)
    {
        if (handle < 2 || handle > 65535) return 0;
        __try
        {
            struct Descriptor { std::uint16_t Handle; std::uint8_t Category, Reserved; } descriptor{static_cast<std::uint16_t>(handle),0x39,0};
            using Key = std::uint32_t(__thiscall*)(void*);
            using Resolve = std::uint32_t(__thiscall*)(void*, std::uint32_t);
            const auto key = reinterpret_cast<Key>(EngineRuntime::RuntimeAddress(0x00A6FE10))(&descriptor);
            if (key && reinterpret_cast<Resolve>(EngineRuntime::RuntimeAddress(0x00A70B80))(reinterpret_cast<void*>(manager),key) == handle) return key;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
        return 0;
    }
    bool SameRecords(const std::vector<AmalurNet::QuestRecord>& a, const std::vector<AmalurNet::QuestRecord>& b)
    {
        return a.size() == b.size() && (a.empty() || !std::memcmp(a.data(),b.data(),a.size()*sizeof(a[0])));
    }
    bool ReadStage(uintptr_t manager, std::uint32_t handle, std::int32_t& stage)
    {
        const auto target = EngineRuntime::RuntimeAddress(0x00FAEEA0);
        const unsigned char expected[]{0x8B,0x44,0x24,4,0x8B,0,0x83,0xF8,2};
        unsigned char actual[sizeof(expected)]{};
        if (!EngineRuntime::ReadBytes(target,actual,sizeof(actual)) || std::memcmp(actual,expected,sizeof(actual))) return false;
        __try
        {
            using Get = std::int32_t(__thiscall*)(void*,const std::uint32_t*);
            stage = reinterpret_cast<Get>(target)(reinterpret_cast<void*>(manager),&handle);
            return stage >= -1;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    bool Track(uintptr_t manager, std::uint32_t key)
    {
        const auto target = EngineRuntime::RuntimeAddress(0x00FED340);
        const unsigned char signature[]{0x53,0x55,0x56,0x8B,0xF1,0x8B,0x86,0x3C,0x01,0,0};
        unsigned char actual[sizeof(signature)]{};
        if (!EngineRuntime::ReadBytes(target,actual,sizeof(actual)) || std::memcmp(actual,signature,sizeof(actual))) return false;
        __try
        {
            using Resolve = std::uint32_t(__thiscall*)(void*, std::uint32_t);
            using Active = bool(__thiscall*)(void*, const std::uint32_t*);
            using Set = void(__thiscall*)(void*, const std::uint32_t*);
            const auto handle = key ? reinterpret_cast<Resolve>(EngineRuntime::RuntimeAddress(0x00A70B80))(reinterpret_cast<void*>(manager),key) : 0;
            if (key && (handle < 2 || StableKey(manager,handle) != key ||
                !reinterpret_cast<Active>(EngineRuntime::RuntimeAddress(0x00FC39E0))(reinterpret_cast<void*>(manager),&handle))) return false;
            std::uint32_t current = 0;
            if (!EngineRuntime::Read(manager+0x13C,current)) return false;
            if (current == handle) return true;
            reinterpret_cast<Set>(target)(reinterpret_cast<void*>(manager),&handle);
            return Manager() == manager && EngineRuntime::Read(manager+0x13C,current) && current == handle;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    // Runs the same native operations as the QUEST.start_quest, set_stage and
    // stop_quest script calls, so rewards and follow-up scripts happen normally.
    bool Apply(uintptr_t manager, const AmalurNet::QuestStep& step)
    {
        using Kind = AmalurNet::QuestStep::Kind;
        const unsigned char startCode[]{0x8B,0x44,0x24,0x04,0x8B,0x00,0x8B,0x0D};
        const unsigned char stageCode[]{0x56,0x8B,0x74,0x24,0x08,0x8B,0x06,0x83,0xF8,0x02};
        const unsigned char stopCode[]{0x51,0x53,0x55,0x56,0x8B,0x74,0x24,0x14,0x8B,0x06};
        const auto address = EngineRuntime::RuntimeAddress(step.What == Kind::Start ? 0x00E65320 : step.What == Kind::Stage ? 0x00FF0310 : 0x00FEAAC0);
        const auto* expected = step.What == Kind::Start ? startCode : step.What == Kind::Stage ? stageCode : stopCode;
        const auto size = step.What == Kind::Start ? sizeof(startCode) : step.What == Kind::Stage ? sizeof(stageCode) : sizeof(stopCode);
        unsigned char actual[16]{};
        if (!manager || !EngineRuntime::ReadBytes(address, actual, size) || std::memcmp(actual, expected, size)) return false;
        __try
        {
            if (step.What == Kind::Start)
            {
                const std::uint32_t key = step.Key;
                return reinterpret_cast<bool(__stdcall*)(const std::uint32_t*)>(address)(&key);
            }
            using Resolve = std::uint32_t(__thiscall*)(void*, std::uint32_t);
            const std::uint32_t handle = reinterpret_cast<Resolve>(EngineRuntime::RuntimeAddress(0x00A70B80))(reinterpret_cast<void*>(manager), step.Key);
            if (handle < 2 || StableKey(manager, handle) != step.Key) return false;
            using Change = void(__thiscall*)(void*, const std::uint32_t*, std::int32_t);
            // stop_quest's second argument: 1 = completed (FF0275).
            reinterpret_cast<Change>(address)(reinterpret_cast<void*>(manager), &handle, step.What == Kind::Stage ? step.Stage : 1);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
}

namespace QuestSync
{
    void Pump()
    {
        static uintptr_t owner = 0, manager = 0;
        static auto previousMode = NetworkManager::Mode::Offline;
        static std::vector<AmalurNet::QuestRecord> handles;
        static AmalurNet::QuestJournal pending;
        static std::uint32_t trackedHandle = 0;
        static std::size_t cursor = 0;
        static bool collecting = false, verifying = false;
        static ULONGLONG nextCapture = 0, nextReport = 0;
        static AmalurNet::QuestFollower follower;
        if (EngineRuntime::IsLoadingScreenUp()) return;
        const auto mode = NetworkManager::GetMode();
        const auto local = PositionTracker::GetRuntimeObject();
        const auto currentManager = Manager();
        const auto now = GetTickCount64();
        if (mode == NetworkManager::Mode::Offline || !EngineRuntime::IsActiveObject(local) ||
            local != owner || mode != previousMode || manager != currentManager)
        {
            handles.clear(); pending = {}; cursor = 0; collecting = verifying = false; nextCapture = 0; follower.Reset();
            owner = local; previousMode = mode; manager = currentManager;
            if (mode == NetworkManager::Mode::Offline || !EngineRuntime::IsActiveObject(local)) return;
        }
        if (!collecting)
        {
            if (now < nextCapture) return;
            nextCapture = now + 1000;
            if (!ReadLists(manager,handles,trackedHandle)) return;
            pending = {}; cursor = 0; collecting = true; verifying = false;
        }
        const auto start = std::chrono::steady_clock::now();
        for (unsigned n = 0; cursor < handles.size() && n < 32; ++n, ++cursor)
        {
            if (n && std::chrono::steady_clock::now()-start > std::chrono::milliseconds(1)) return;
            std::int32_t stage = -1;
            if (!ReadStage(manager,handles[cursor].Key,stage)) { collecting = false; return; }
            if (verifying)
            {
                // A resource slot can be reused while a multi-frame capture is
                // in progress. Matching stage IDs alone do not prove identity.
                if (pending.Records[cursor].Stage != stage ||
                    pending.Records[cursor].Key != StableKey(manager,handles[cursor].Key))
                { collecting = false; return; }
            }
            else
            {
                const auto key = StableKey(manager,handles[cursor].Key);
                if (!key) { collecting = false; return; }
                pending.Records.push_back({key,handles[cursor].State,stage});
                if (handles[cursor].Key == trackedHandle && handles[cursor].State == 1) pending.Tracked = key;
            }
        }
        if (cursor < handles.size()) return;
        if (!verifying) { verifying = true; cursor = 0; return; }
        collecting = false;
        std::vector<AmalurNet::QuestRecord> current;
        std::uint32_t tracked = 0;
        if (!ReadLists(manager,current,tracked) || tracked != trackedHandle || !SameRecords(current,handles)) return;
        // A nonzero tracked quest outside the active list is not interpreted as
        // "clear tracking". Wait for the native journal transition to settle.
        if (trackedHandle >= 2 && !pending.Tracked) return;
        std::sort(pending.Records.begin(),pending.Records.end(),[](const auto& a,const auto& b){return a.Key<b.Key;});
        if (!AmalurNet::ValidQuestJournal(pending)) return;
        if (mode == NetworkManager::Mode::Host) NetworkManager::PublishQuestJournal(pending);
        else
        {
            AmalurNet::QuestJournal host;
            if (!NetworkManager::GetHostQuestJournal(host)) return;
            const bool equivalent = SameRecords(pending.Records,host.Records);
            const bool stagesKnown = std::all_of(pending.Records.begin(),pending.Records.end(),
                [](const auto& record) { return record.Stage >= 0; });
            AmalurNet::QuestStep step{};
            if (follower.Next(host, pending, step))
            {
                const bool applied = Apply(manager, step);
                Logger::WriteFormat(Logger::Level::Info, "Quest %08X follows the host: %s stage=%d ok=%d", step.Key,
                    step.What == AmalurNet::QuestStep::Kind::Start ? "start" : step.What == AmalurNet::QuestStep::Kind::Stage ? "stage" : "complete",
                    step.Stage, applied ? 1 : 0);
                nextCapture = 0; // compare again before anything else
                return;
            }
            // Tracking is only shared on equivalent journals.
            // Two unavailable stage readings (-1) are not evidence that the
            // journals agree. Retry after the resources have loaded.
            const bool tracking = equivalent && stagesKnown && Track(manager,host.Tracked);
            if (now >= nextReport)
            {
                Logger::WriteFormat(Logger::Level::Info,
                    "Quest journal host=%u local=%u membershipStageMatch=%u stagesKnown=%u tracking=%u hostTracked=%08X; objective counters are not replicated",
                    static_cast<unsigned>(host.Records.size()),static_cast<unsigned>(pending.Records.size()),equivalent?1u:0u,stagesKnown?1u:0u,tracking?1u:0u,host.Tracked);
                nextReport = now + 5000;
            }
        }
    }
}
