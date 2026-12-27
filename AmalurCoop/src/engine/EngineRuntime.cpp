#include "engine/EngineRuntime.h"
#include <algorithm>
#include "network/NetworkProtocol.h"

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
        // VirtualQuery walks the whole region (up to 0.3 ms), so remember the answer
        // across frames; SEH still guards every actual copy.
        struct Region { uintptr_t Begin = 0, End = 0; DWORD Stamp = 0; };
        static thread_local Region regions[32]{};
        static thread_local unsigned nextRegion = 0;
        const DWORD now = GetTickCount();
        Region* match = nullptr;
        for (auto& region : regions)
        {
            if (now - region.Stamp < 250 && address >= region.Begin && address < region.End &&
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

    bool IsLoadingScreenUp()
    {
        uintptr_t world = 0; std::uint8_t flags = 0;
        return Read(RuntimeAddress(0x019FE9C4), world) && world && Read(world + 0x1598, flags) && (flags & 4);
    }

    bool ReadGatewayOpen(uintptr_t object, bool& open)
    {
        const auto gateway = GetComponent(object, 13, true);
        std::uint8_t flags = 0;
        if (!gateway || !Read(gateway + 0x28, flags)) return false;
        open = (flags & 1) != 0;
        return true;
    }

    bool SetGatewayOpen(std::uint32_t handle, uintptr_t object, bool open)
    {
        bool current = false;
        if (!object || ResolveActorHandle(handle) != object || !IsActiveObject(object) ||
            !ReadGatewayOpen(object, current)) return false;
        if (current == open) return true;
        // Native set_gateway_open/closed use the registry handle and RET 4.
        const auto entry = RuntimeAddress(open ? 0xE3AAD0 : 0xE3AB40);
        const unsigned char prefix[]{0x8B,0x44,0x24,0x04,0x8B,0x0D};
        unsigned char actual[sizeof(prefix)]{};
        if (!ReadBytes(entry, actual, sizeof(actual)) || std::memcmp(actual, prefix, sizeof(prefix))) return false;
        __try
        {
            using Set = void(__stdcall*)(std::uint32_t);
            reinterpret_cast<Set>(entry)(handle);
            return ResolveActorHandle(handle) == object && ReadGatewayOpen(object, current) && current == open;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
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

    std::uint32_t GetRuntimeActorSlotCount()
    {
        const auto root = GetRuntimeRoot();
        std::uint32_t count = 0;
        if (!root || !Read(root + kObjectRegistryOffset + kObjectCountOffset, count) || count > 65536)
            return 0;
        return count;
    }

    std::uint32_t GetRuntimeActorHandleAt(std::uint32_t index)
    {
        const auto root = GetRuntimeRoot();
        uintptr_t handles = 0;
        std::uint32_t handle = 0;
        if (!root || index >= GetRuntimeActorSlotCount() ||
            !Read(root + kObjectRegistryOffset + kHandleTableOffset, handles) || !handles ||
            !Read(handles + index * sizeof(handle), handle) || (handle & 0xFFFFu) != index)
            return 0;
        return handle;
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

    bool SpawnActor(std::uint32_t typeKey, const float (&position)[3], std::uint32_t referenceHandle, std::uint32_t& handle)
    {
        handle = 0;
        const auto reference = ResolveActorHandle(referenceHandle);
        std::uint8_t loading = 0;
        uintptr_t world = 0;
        if (!typeKey || !IsActiveObject(reference) || !GetComponent(reference, 6, true) ||
            !Read(RuntimeAddress(0x019FE9C4), world) || !world || !Read(world + 0x107D, loading) || (loading & 3)) return false;
        // Script create_actor -> E423B0(out, &typeKey, x, y, z, reference), RET 18h.
        // It resolves the key itself and yields handle 0 for an unknown type.
        const auto target = RuntimeAddress(0x00E423B0);
        const unsigned char expected[]{0x83,0xEC,0x20,0x8B,0x44,0x24,0x28,0x8B,0x00};
        unsigned char actual[sizeof(expected)]{};
        if (!ReadBytes(target, actual, sizeof(actual)) || std::memcmp(actual, expected, sizeof(actual))) return false;
        __try
        {
            using Create = std::uint32_t*(__stdcall*)(std::uint32_t*, const std::uint32_t*, float, float, float, std::uint32_t);
            std::uint32_t created = 0;
            reinterpret_cast<Create>(target)(&created, &typeKey, position[0], position[1], position[2], referenceHandle);
            if (!created || created == referenceHandle || !IsActiveObject(ResolveActorHandle(created))) return false;
            handle = created;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    bool DestroyActor(std::uint32_t handle, uintptr_t expectedObject)
    {
        // Script destroy_actor uses F32170(registry, handle, true), which queues
        // destruction for the engine's safe update phase rather than freeing now.
        if (!handle) return true;
        const auto object = ResolveActorHandle(handle);
        if (!object || (expectedObject && object != expectedObject)) return true; // already gone/reused
        const auto root = GetRuntimeRoot();
        const auto target = RuntimeAddress(0x00F32170);
        const unsigned char expected[]{0x53,0x8B,0x5C,0x24,0x08,0x56,0x57,0x53};
        unsigned char actual[sizeof(expected)]{};
        if (!root || !ReadBytes(target, actual, sizeof(actual)) || std::memcmp(actual, expected, sizeof(actual))) return false;
        __try
        {
            using Destroy = void(__thiscall*)(void*, std::uint32_t, bool);
            reinterpret_cast<Destroy>(target)(reinterpret_cast<void*>(root + kObjectRegistryOffset), handle, true);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    int GetActorRelation(uintptr_t runtimeObject, std::uint32_t otherHandle)
    {
        const auto faction = GetComponent(runtimeObject, 8, true);
        if (!faction || !ResolveActorHandle(otherHandle)) return -1;
        __try { return reinterpret_cast<int(__thiscall*)(void*, std::uint32_t)>(RuntimeAddress(0x00F508B0))(reinterpret_cast<void*>(faction), otherHandle); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    }

    bool ApplyActorDeath(std::uint32_t handle, uintptr_t expectedObject, std::uint32_t killer)
    {
        std::uint32_t current = 0, maximum = 0;
        if (!expectedObject || ResolveActorHandle(handle) != expectedObject ||
            !GetActorHealth(expectedObject, current, maximum)) return false;
        if (!current) return true;
        const auto target = RuntimeAddress(0x00F8D070);
        const unsigned char expected[]{0x81,0xEC,0xF8,0x01,0x00,0x00,0x53,0x55,0x56,0x57,0x8B,0xF9};
        unsigned char actual[sizeof(expected)]{};
        if (!ReadBytes(target, actual, sizeof(actual)) || std::memcmp(actual, expected, sizeof(actual))) return false;
        __try
        {
            // kill_actor E79BFF..E79C1C takes the killer's handle, or zero.
            const std::uint32_t source = killer && ResolveActorHandle(killer) ? killer : 0;
            using Kill = void(__thiscall*)(void*, const std::uint32_t*, int, int);
            reinterpret_cast<Kill>(target)(reinterpret_cast<void*>(expectedObject), &source, 0, 0);
            return ResolveActorHandle(handle) != expectedObject ||
                (GetActorHealth(expectedObject, current, maximum) && !current);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    std::uint32_t GetActorExperience(std::uint32_t handle, std::uint32_t player)
    {
        // Native half of ACTOR.get_exp_value (E80960).
        const auto target = RuntimeAddress(0x00E39E80);
        const unsigned char expected[]{0x83,0xEC,0x14,0x8B,0x44,0x24,0x18,0x57,0x6A,0x08};
        unsigned char actual[sizeof(expected)]{};
        if (!ResolveActorHandle(handle) || !ResolveActorHandle(player) || !ReadBytes(target, actual, sizeof(actual)) ||
            std::memcmp(actual, expected, sizeof(actual))) return 0;
        __try
        {
            using Value = std::int32_t(__stdcall*)(std::uint32_t, std::uint32_t);
            const auto value = reinterpret_cast<Value>(target)(handle, player);
            return value > 0 && value < 1000000 ? static_cast<std::uint32_t>(value) : 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    }

    // PartFaction (component 8): handles at +68/+6C, ranks at +78/+7C. Handles
    // are registry category 0x41, so keys translate between processes.
    bool GetActorFactions(uintptr_t runtimeObject, std::uint32_t (&keys)[kMaxFactions], unsigned& count)
    {
        count = 0;
        const auto component = GetComponent(runtimeObject, 8, true);
        uintptr_t data = 0; std::uint32_t total = 0;
        if (!component || !Read(component + 0x68, data) || !Read(component + 0x6C, total) || total > kMaxFactions ||
            (total && !data)) return false;
        for (std::uint32_t i = 0; i < total; ++i)
        {
            std::uint32_t handle = 0;
            if (!Read(data + i * 4, handle)) return false;
            if (handle < 2 || handle > 32767) continue;
            __try
            {
                std::uint32_t descriptor = handle | (0x41u << 16);
                keys[count] = reinterpret_cast<std::uint32_t(__thiscall*)(void*)>(RuntimeAddress(0x00A6FE10))(&descriptor);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
            if (!keys[count]) return false;
            ++count;
        }
        std::sort(keys, keys + count);
        return true;
    }

    bool SetActorFactions(std::uint32_t handle, uintptr_t expectedObject, const std::uint32_t* keys, unsigned count)
    {
        const auto component = expectedObject && ResolveActorHandle(handle) == expectedObject ? GetComponent(expectedObject, 8, true) : 0;
        const auto target = RuntimeAddress(0x00ED62C0);
        const unsigned char expected[]{0x53,0x56,0x8B,0xD9,0x57,0x8B,0x7C,0x24,0x10,0x8D,0x73,0x68};
        unsigned char actual[sizeof(expected)]{};
        if (!component || count > kMaxFactions || !ReadBytes(target, actual, sizeof(actual)) ||
            std::memcmp(actual, expected, sizeof(actual))) return false;
        struct Array { const void* Data; std::uint32_t Count, Capacity; std::uint16_t Tag, Growth; };
        std::uint32_t handles[kMaxFactions]{}, ranks[kMaxFactions]{};
        __try
        {
            auto* manager = *reinterpret_cast<void**>(RuntimeAddress(0x019F4E34));
            if (!manager) return false;
            for (unsigned i = 0; i < count; ++i)
            {
                const auto resolved = reinterpret_cast<int(__thiscall*)(void*, std::uint32_t)>(RuntimeAddress(0x00A70B80))(manager, keys[i]);
                if (resolved < 2) return false;
                handles[i] = static_cast<std::uint32_t>(resolved);
            }
            // copy_factions ED7FB0 passes the source component's two arrays.
            const Array factions{ handles, count, count, 0x27, 0xFFFF }, rank{ ranks, count, count, 0x27, 0xFFFF };
            reinterpret_cast<void(__thiscall*)(void*, const Array*, const Array*)>(target)(reinterpret_cast<void*>(component), &factions, &rank);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    bool ExchangeActorRegeneration(uintptr_t runtimeObject, std::int32_t value, std::int32_t& previous)
    {
        const auto component = GetComponent(runtimeObject, 1, true);
        if (!component || !Read(component + 0x98, previous)) return false;
        if (previous == value) return true;
        __try { *reinterpret_cast<std::int32_t*>(component + 0x98) = value; return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    bool ModifyActorHealth(std::uint32_t handle, uintptr_t expectedObject, std::int32_t delta)
    {
        const auto target = RuntimeAddress(0x00E397D0);
        const unsigned char expected[]{0x83,0xEC,0x08,0xF6,0x80,0x7D,0x10,0,0,3};
        unsigned char actual[sizeof(expected)]{};
        if (!expectedObject || ResolveActorHandle(handle) != expectedObject ||
            !ReadBytes(target + 5, actual, sizeof(actual)) || std::memcmp(actual, expected, sizeof(actual))) return false;
        __try
        {
            using Modify = void(__stdcall*)(std::uint32_t, std::int32_t);
            reinterpret_cast<Modify>(target)(handle, delta);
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
            !GetActorHealth(expectedObject, current, localMaximum) || !current) return false;
        // Preserve the host health fraction when level scaling differs between saves.
        const auto expectedMaximum = localMaximum;
        health = ScaleLivingHealth(health, maximum, localMaximum);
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
                GetActorHealth(expectedObject, current, localMaximum) && current == health && localMaximum == expectedMaximum;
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

    bool SetActorHidden(uintptr_t runtimeObject, bool hidden)
    {
        // F11900 is the engine's own show/hide on the rendering component (C7).
        static const std::uint8_t kCode[] = { 0x51, 0xB0, 0x01, 0x84, 0x81, 0xF1, 0x00, 0x00, 0x00 };
        const auto target = RuntimeAddress(0x00F11900);
        const auto rendering = runtimeObject ? GetComponent(runtimeObject, 7, true) : 0;
        std::uint8_t actual[sizeof(kCode)]{};
        if (!rendering || !ReadBytes(target, actual, sizeof(actual)) || std::memcmp(actual, kCode, sizeof(actual)) != 0) return false;
        __try { reinterpret_cast<void(__thiscall*)(uintptr_t, bool)>(target)(rendering, hidden); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    int GrowLoadingScreenPool()
    {
        constexpr std::uint32_t kSlots = 64;
        // Free entries hold the next free index in the low half; FFFF ends the list.
        static std::uint32_t slots[kSlots], objects[kSlots];
        static const std::uint8_t kAllocate[] = { 0x53, 0x8B, 0x5C, 0x24, 0x08, 0x55, 0x8B, 0x6C, 0x24, 0x10,
            0x56, 0x57, 0x8B, 0xF9, 0x8D, 0x8F, 0xEC, 0x07, 0x00, 0x00 };
        std::uint8_t actual[sizeof(kAllocate)]{};
        if (!ReadBytes(RuntimeAddress(0x00CD1E50), actual, sizeof(actual)) || std::memcmp(actual, kAllocate, sizeof(actual)) != 0) return -1;
        std::uint32_t renderer = 0;
        if (!Read(RuntimeAddress(0x019FDFB4), renderer) || !renderer) return 0;
        const uintptr_t pool = renderer + 0x7EC;
        std::uint32_t table = 0, capacity = 0, owners = 0;
        if (!Read(pool, table) || !Read(pool + 8, capacity) || !Read(renderer + 0x83C, owners) || !table || !owners) return 0;
        if (capacity != 2) return -1;
        using Lock = void(__thiscall*)(void*);
        const auto lock = reinterpret_cast<void*>(pool + 0x18);
        __try
        {
            reinterpret_cast<Lock>(RuntimeAddress(0x00AFB650))(lock);
            auto* words = reinterpret_cast<std::uint32_t*>(pool);
            for (std::uint32_t i = 0; i < capacity; ++i)
            {
                slots[i] = reinterpret_cast<std::uint32_t*>(table)[i];
                objects[i] = reinterpret_cast<std::uint32_t*>(owners)[i];
            }
            for (std::uint32_t i = capacity; i + 1 < kSlots; ++i) slots[i] = 0xFFFF0000u | (i + 1);
            slots[kSlots - 1] = 0xFFFF0000u | (words[3] & 0xFFFFu);
            *reinterpret_cast<std::uint32_t*>(renderer + 0x83C) = static_cast<std::uint32_t>(reinterpret_cast<uintptr_t>(objects));
            words[0] = static_cast<std::uint32_t>(reinterpret_cast<uintptr_t>(slots));
            words[2] = kSlots;
            words[3] = capacity;
            reinterpret_cast<Lock>(RuntimeAddress(0x00AFB670))(lock);
            return 1;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    }
}
