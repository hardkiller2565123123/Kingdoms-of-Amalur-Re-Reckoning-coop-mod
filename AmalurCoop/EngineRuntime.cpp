#include "EngineRuntime.h"
#include "NetworkProtocol.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace
{
    constexpr uintptr_t kIdaImageBase = 0x00400000;
    constexpr uintptr_t kRuntimeRootGlobalIda = 0x019FEC38;

    constexpr uintptr_t kObjectRegistryOffset = 0x2238;
    constexpr uintptr_t kObjectTableOffset = 0x0C;
    constexpr uintptr_t kHandleTableOffset = 0x1C;
    constexpr uintptr_t kObjectCountOffset = 0x20;
    constexpr uintptr_t kObjectFlagsOffset = 0x10C;
    constexpr uintptr_t kComponentArrayOffset = 0x3C;
    constexpr uintptr_t kComponentFlagsOffset = 0x20;
    constexpr uintptr_t kActorDefinitionHandleOffset = 0xEC;

    bool IsReadableProtection(DWORD protect)
    {
        if (protect & (PAGE_GUARD | PAGE_NOACCESS))
            return false;

        const DWORD readable =
            PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
            PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        return (protect & readable) != 0;
    }
}

namespace EngineRuntime
{
    uintptr_t RuntimeAddress(uintptr_t idaAddress)
    {
        static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        return (base && idaAddress >= kIdaImageBase)
            ? base + (idaAddress - kIdaImageBase)
            : 0;
    }

    bool ReadBytes(uintptr_t address, void* destination, std::size_t size)
    {
        if (!address || !destination || !size)
            return false;

        // Runtime field reads cluster in a handful of committed heap regions.
        // Re-querying every scalar is especially costly through sandbox hooks.
        // Cache region permissions briefly; SEH still guards every actual copy.
        struct Region { uintptr_t Begin = 0, End = 0; DWORD Stamp = 0; };
        static thread_local Region regions[32]{};
        static thread_local unsigned nextRegion = 0;
        const DWORD now = GetTickCount();
        Region* match = nullptr;
        for (auto& region : regions)
        {
            if (now - region.Stamp < 16 && address >= region.Begin && address < region.End &&
                size <= region.End - address) { match = &region; break; }
        }
        if (!match)
        {
            MEMORY_BASIC_INFORMATION info{};
            if (!VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) ||
                info.State != MEM_COMMIT || !IsReadableProtection(info.Protect)) return false;
            const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
            if (address >= regionEnd || size > regionEnd - address) return false;
            match = &regions[nextRegion++ % 32];
            *match = { reinterpret_cast<uintptr_t>(info.BaseAddress), regionEnd, now };
        }

        __try
        {
            std::memcpy(destination, reinterpret_cast<const void*>(address), size);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (match) *match = {};
            std::memset(destination, 0, size);
            return false;
        }
    }

    uintptr_t GetRuntimeRoot()
    {
        uintptr_t root = 0;
        Read(RuntimeAddress(kRuntimeRootGlobalIda), root);
        return root;
    }

    uintptr_t ResolveActorHandle(std::uint32_t handle)
    {
        if ((handle & 0x0FFF0000u) == 0)
            return 0;

        const uintptr_t root = GetRuntimeRoot();
        if (!root)
            return 0;

        const uintptr_t registry = root + kObjectRegistryOffset;
        const std::uint16_t index = static_cast<std::uint16_t>(handle);

        std::uint32_t count = 0;
        uintptr_t handleTable = 0;
        uintptr_t objectTable = 0;
        std::uint32_t storedHandle = 0;
        uintptr_t object = 0;

        if (!Read(registry + kObjectCountOffset, count) || index >= count ||
            !Read(registry + kHandleTableOffset, handleTable) || !handleTable ||
            !Read(registry + kObjectTableOffset, objectTable) || !objectTable ||
            !Read(handleTable + static_cast<uintptr_t>(index) * sizeof(std::uint32_t), storedHandle) ||
            storedHandle != handle ||
            !Read(objectTable + static_cast<uintptr_t>(index) * sizeof(uintptr_t), object))
        {
            return 0;
        }

        return object;
    }

    bool IsActiveObject(uintptr_t runtimeObject)
    {
        std::uint16_t flags = 0;
        return runtimeObject && Read(runtimeObject + kObjectFlagsOffset, flags) && (flags & 1) != 0;
    }

    bool IsActiveComponent(uintptr_t component)
    {
        std::uint8_t flags = 0;
        return component && Read(component + kComponentFlagsOffset, flags) && (flags & 1) != 0;
    }

    uintptr_t GetComponent(uintptr_t runtimeObject, unsigned int componentId, bool requireActive)
    {
        if (!runtimeObject)
            return 0;

        uintptr_t component = 0;
        if (!Read(
                runtimeObject + kComponentArrayOffset +
                    static_cast<uintptr_t>(componentId) * sizeof(uintptr_t),
                component) ||
            !component)
        {
            return 0;
        }

        if (requireActive && !IsActiveComponent(component))
            return 0;

        return component;
    }

    std::uint32_t GetActorDefinitionHandle(uintptr_t runtimeObject)
    {
        std::uint32_t handle = 0;
        if (!runtimeObject || !Read(runtimeObject + kActorDefinitionHandleOffset, handle))
            return 0;
        return handle;
    }

    uintptr_t GetPersistentActorTable(std::uint32_t& count)
    {
        count = 0;
        uintptr_t world = 0, table = 0;
        if (!Read(RuntimeAddress(0x019FE9C4), world) || !world ||
            !Read(world + 0x3994 + 0x5C, count) || count > 65536 ||
            !Read(world + 0x3994 + 0x18, table)) { count = 0; return 0; }
        return table;
    }

    bool GetPersistentActorAt(std::uint32_t index, std::uint32_t& key, std::uint32_t& handle)
    {
        key = handle = 0;
        std::uint32_t count = 0, candidate = 0, actor = 0;
        uintptr_t world = 0, keys = 0, record = 0;
        const auto table = GetPersistentActorTable(count);
        if (!table || index < 2 || index >= count ||
            !Read(RuntimeAddress(0x019FE9C4), world) || !world ||
            !Read(world + 0x3994 + 0x6C, keys) || !keys ||
            !Read(keys + index * 4, candidate) || !candidate ||
            !Read(table + index * 4, record) || !record ||
            !Read(record + 0x50, actor) || !ResolveActorHandle(actor)) return false;
        // get_object (E53470) resolves an authored key through this manager,
        // then reads record+50. Verify the inverse key->index before using it.
        const auto lookup = RuntimeAddress(0x00A70B80);
        const unsigned char expected[]{0x83,0x7C,0x24,0x04,0x00,0x56};
        unsigned char actual[sizeof(expected)]{};
        if (!ReadBytes(lookup, actual, sizeof(actual)) || std::memcmp(expected, actual, sizeof(actual))) return false;
        __try
        {
            using Lookup = int(__thiscall*)(void*, std::uint32_t);
            if (reinterpret_cast<Lookup>(lookup)(reinterpret_cast<void*>(world + 0x3994), candidate) != static_cast<int>(index)) return false;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        key = candidate; handle = actor;
        return true;
    }

    bool GetActorHealth(uintptr_t runtimeObject, std::uint32_t& current, std::uint32_t& maximum)
    {
        current = maximum = 0;
        if (!IsActiveObject(runtimeObject)) return false;
        const auto component = GetComponent(runtimeObject, 1, true);
        std::uint32_t health = 0;
        std::int32_t limit = 0;
        if (!component || !Read(component + 0x48, health) || !Read(component + 0x4C, limit)) return false;
        // E390F0 returns current; E39540 clamps the signed maximum to at least 1.
        const auto maxHealth = static_cast<std::uint32_t>(limit < 1 ? 1 : limit);
        if (health > maxHealth) return false;
        current = health; maximum = maxHealth;
        return true;
    }

    bool ReadWorldClock(std::uint32_t& ticks)
    {
        uintptr_t world = 0;
        std::uint32_t period = 0;
        return Read(RuntimeAddress(0x019FE9C4), world) && world &&
            Read(RuntimeAddress(0x019534F0), period) && period == AmalurNet::WorldDayTicks &&
            Read(world + 0x304C, ticks) && ticks < period;
    }

    bool AlignWorldClock(std::uint32_t ticks)
    {
        uintptr_t world = 0, lighting = 0;
        std::uint8_t locked = 0, loading = 0;
        if (ticks >= AmalurNet::WorldDayTicks || !Read(RuntimeAddress(0x019FE9C4), world) || !world ||
            !Read(world + 0x3050, locked) || (locked & 1) || !Read(world + 0x107D, loading) || (loading & 3) ||
            !Read(RuntimeAddress(0x019FE00C), lighting) || !lighting) return false;
        const auto set = RuntimeAddress(0x00DC6080), refresh = RuntimeAddress(0x00C9F210);
        const unsigned char setCode[]{0x83,0xEC,8,0xF3,0x0F,0x10,0x44,0x24,0x0C};
        const unsigned char refreshCode[]{0x8B,0x44,0x24,4,0x89,0x41,0x1C};
        unsigned char a[sizeof(setCode)]{}, b[sizeof(refreshCode)]{};
        if (!ReadBytes(set,a,sizeof(a)) || std::memcmp(a,setCode,sizeof(a)) ||
            !ReadBytes(refresh,b,sizeof(b)) || std::memcmp(b,refreshCode,sizeof(b))) return false;
        __try
        {
            // DD1250 calls DC6080 on the day/time pair and publishes the result
            // to C9F210. Keep the argument below 24 so the day never advances.
            const float hours = static_cast<float>((ticks > 86399990u ? 86399990u : ticks) / 3600000.0);
            using SetHour = void(__thiscall*)(void*, float);
            using Refresh = void(__thiscall*)(void*, std::uint32_t);
            reinterpret_cast<SetHour>(set)(reinterpret_cast<void*>(world + 0x3048), hours);
            reinterpret_cast<Refresh>(refresh)(reinterpret_cast<void*>(lighting),
                *reinterpret_cast<std::uint32_t*>(world + 0x304C));
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    bool ApplyLivingActorHealth(std::uint32_t handle, uintptr_t expectedObject,
        std::uint32_t health, std::uint32_t maximum)
    {
        std::uint32_t current = 0, localMaximum = 0;
        if (!health || health > maximum || maximum > 0x7FFFFFFFu || !expectedObject ||
            ResolveActorHandle(handle) != expectedObject ||
            !GetActorHealth(expectedObject, current, localMaximum) || !current || localMaximum != maximum) return false;
        if (current == health) return true;
        const auto target = RuntimeAddress(0x00E397D0);
        // Skip the relocated absolute global operand; validate the wrapper's
        // world-state gate and RET-8 ABI mapped in verify_health_mutation.py.
        const unsigned char expected[]{0x83,0xEC,0x08,0xF6,0x80,0x7D,0x10,0,0,3};
        unsigned char actual[sizeof(expected)]{};
        if (!ReadBytes(target + 5, actual, sizeof(actual)) || std::memcmp(actual, expected, sizeof(actual))) return false;
        __try
        {
            using Modify = void(__stdcall*)(std::uint32_t, std::int32_t);
            const auto delta = static_cast<std::int32_t>(health) - static_cast<std::int32_t>(current);
            reinterpret_cast<Modify>(target)(handle, delta);
            // Script notifications may remove/change the actor. Re-resolve it
            // before reading again; no cached component access after the call.
            return ResolveActorHandle(handle) == expectedObject &&
                GetActorHealth(expectedObject, current, localMaximum) && current == health && localMaximum == maximum;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    std::uint32_t GetActorSpaceKey(std::uint32_t actorHandle)
    {
        const auto object = ResolveActorHandle(actorHandle);
        if (!object || !IsActiveObject(object) || !GetComponent(object, 6, true)) return 0;
        // Script get_actor_space -> E76AF0: output key, actor handle, RET 8.
        // It resolves C6 -> space resource -> category 0x32 stable key.
        const auto target = RuntimeAddress(0x00E76AF0);
        const unsigned char expected[]{0x83,0xEC,0x10,0x8B,0x44,0x24,0x18};
        unsigned char actual[sizeof(expected)]{};
        if (!ReadBytes(target, actual, sizeof(actual)) || std::memcmp(actual, expected, sizeof(actual))) return 0;
        __try
        {
            std::uint32_t key = 0;
            using Lookup = std::uint32_t*(__thiscall*)(void*, std::uint32_t*, std::uint32_t);
            reinterpret_cast<Lookup>(target)(nullptr, &key, actorHandle);
            return key;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    }
}
