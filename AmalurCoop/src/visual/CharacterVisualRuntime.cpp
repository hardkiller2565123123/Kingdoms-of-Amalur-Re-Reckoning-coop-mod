#include "visual/CharacterVisualRuntime.h"
#include "visual/CharacterVisualArchive.h"
#include "engine/NativeVisualCalls.h"
#include "engine/EngineRuntime.h"
#include "core/Logger.h"
#include "player/PositionTracker.h"
#include <Windows.h>
#include <array>
#include <iterator>
#include <map>
#include <cstddef>
#include <cstring>
#include <set>

namespace
{
    struct Archive
    {
        void** Vtable = nullptr;
        void* DynamicBuffer = nullptr;
        std::uint8_t* Buffer = nullptr;
        std::uint32_t Size = 0;
        std::uint32_t Offset = 0;
        std::uint32_t* Chunks = nullptr;
        std::uint32_t Depth = 0;
        std::uint32_t Capacity = 0;
        std::uint16_t Allocator = 0;
        std::int16_t Growth = -1;
    };
    static_assert(sizeof(void*) == 4);
    static_assert(offsetof(Archive, Offset) == 0x10);
    static_assert(offsetof(Archive, Chunks) == 0x14);
    void __fastcall ReadArchive(Archive* stream, void*, void* destination, std::uint32_t count)
    {
        if (stream->Offset > stream->Size || count > stream->Size - stream->Offset)
            RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
        std::memcpy(destination, stream->Buffer + stream->Offset, count);
        stream->Offset += count;
    }
    constexpr unsigned TextureOffsets[]{ 0x2C, 0x34, 0x38 };
    constexpr unsigned ColorOffsets[]{ 0x30, 0x5C, 0x3C, 0x48, 0x40, 0x44, 0x4C, 0x50, 0x54, 0x58 };
    struct Materials { std::uint32_t Keys[3]{}; std::uint32_t Colors[10]{}; };
    static_assert(sizeof(Materials) == 52);
    bool CaptureMaterials(uintptr_t stats, Materials* result)
    {
        uintptr_t vt = 0;
        if (!EngineRuntime::Read(stats, vt) || vt != EngineRuntime::RuntimeAddress(0x017562E4)) return false;
        __try
        {
            using Key = std::uint32_t(__thiscall*)(void*);
            for (unsigned i = 0; i < 3; ++i)
            {
                const auto handle = *reinterpret_cast<int*>(stats + TextureOffsets[i]);
                if (handle >= 2)
                {
                    if (handle > 32767) return false;
                    std::uint32_t descriptor = static_cast<std::uint32_t>(handle) | (3u << 16);
                    result->Keys[i] = reinterpret_cast<Key>(EngineRuntime::RuntimeAddress(0x00A6FE10))(&descriptor);
                    if (!result->Keys[i]) return false;
                }
            }
            for (unsigned i = 0; i < 10; ++i)
                result->Colors[i] = *reinterpret_cast<std::uint32_t*>(stats + ColorOffsets[i]);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    // What the last failed apply was waiting for; assets a peer just equipped
    // may still be loading here.
    char g_waiting[96] = "";
    void Waiting(const char* what, std::uint32_t key, int handle, unsigned flags)
    {
        sprintf_s(g_waiting, "%s key=%08X handle=%d flags=%02X", what, key, handle, flags);
    }
    // Is this asset in memory? If nobody has asked for it yet, request it the
    // way the engine's own callers do (C4E233, C5C934, C7E930, C87D81) and
    // report false; the apply is retried. The post-load step (D1B850) takes and
    // drops a reference, so an asset nobody holds is unloaded the moment it
    // arrives and stays marked loaded but empty (flags 0C, null object) for the
    // rest of the session. Hold one first; ReleaseRequested drops it later.
    // Flags +28: 1 file pending, 2 requested, 4 loaded, 8 streamed, 10 missing.
    struct Requested { void* Manager; int Handle; };
    Requested g_requested[256]{};
    unsigned g_requestedCount = 0;
    using ReferenceFn = void(__thiscall*)(void*, int);
    ReferenceFn Reference(void* manager, unsigned slot)
    {
        return *reinterpret_cast<ReferenceFn*>(*reinterpret_cast<uintptr_t*>(manager) + slot);
    }
    // The applied render tree now holds its own references.
    void ReleaseRequested()
    {
        __try
        {
            unsigned kept = 0;
            for (unsigned i = 0; i < g_requestedCount; ++i)
            {
                const auto entry = g_requested[i];
                const auto flags = (*reinterpret_cast<std::uint8_t**>(reinterpret_cast<uintptr_t>(entry.Manager) + 0x28))[entry.Handle];
                if (flags & 0x14) Reference(entry.Manager, 0xA8)(entry.Manager, entry.Handle);
                else g_requested[kept++] = entry; // still loading, perhaps for another player
            }
            g_requestedCount = kept;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { g_requestedCount = 0; }
    }
    bool AssetReady(void* manager, int handle, const char* what, std::uint32_t key)
    {
        const auto base = reinterpret_cast<uintptr_t>(manager);
        const auto flags = (*reinterpret_cast<std::uint8_t**>(base + 0x28))[handle];
        const auto object = (*reinterpret_cast<void***>(base + 0x18))[handle];
        const bool ready = (flags & 0x14) == 4 && object;
        // Hold ready assets as well: replacing the render tree destroys the old
        // one first, which would unload every model both of them use.
        unsigned held = 0;
        while (held < g_requestedCount && (g_requested[held].Manager != manager || g_requested[held].Handle != handle)) ++held;
        if (held == g_requestedCount && held < std::size(g_requested) && (ready || !(flags & 0x1F)))
        {
            Reference(manager, 0xA4)(manager, handle);
            g_requested[g_requestedCount++] = { manager, handle };
            using Request = int(__thiscall*)(void*, int, int, int);
            if (!ready) reinterpret_cast<Request>(EngineRuntime::RuntimeAddress(0x00A71D60))(manager, handle, -1, 5);
        }
        if (!ready) Waiting(what, key, handle, flags);
        return ready;
    }
    bool ResolveMaterials(const Materials* materials, int* handles)
    {
        __try
        {
            auto* manager = *reinterpret_cast<void**>(EngineRuntime::RuntimeAddress(0x019F4D3C));
            if (!manager) return false;
            bool ready = true;
            using Resolve = int(__thiscall*)(void*, std::uint32_t);
            for (unsigned i = 0; i < 3; ++i)
            {
                handles[i] = materials->Keys[i] ? reinterpret_cast<Resolve>(
                    EngineRuntime::RuntimeAddress(0x00A70B80))(manager, materials->Keys[i]) : 0;
                if (materials->Keys[i] && handles[i] < 2) { Waiting("texture", materials->Keys[i], handles[i], 0); return false; }
                if (handles[i] >= 2 && !AssetReady(manager, handles[i], "texture", materials->Keys[i])) ready = false;
            }
            return ready;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    bool ApplyMaterials(uintptr_t stats, uintptr_t rendering, const Materials* materials, const int* handles)
    {
        __try
        {
            auto* manager = *reinterpret_cast<void**>(EngineRuntime::RuntimeAddress(0x019F4D3C));
            const auto vt = *reinterpret_cast<uintptr_t*>(manager);
            using Ref = void(__thiscall*)(void*, int);
            const auto retain = *reinterpret_cast<Ref*>(vt + 0xA4);
            const auto release = *reinterpret_cast<Ref*>(vt + 0xA8);
            for (unsigned i = 0; i < 3; ++i)
            {
                auto& previous = *reinterpret_cast<int*>(stats + TextureOffsets[i]);
                if (previous == handles[i]) continue;
                if (handles[i] >= 2) retain(manager, handles[i]);
                const int old = previous; previous = handles[i];
                if (old >= 2) release(manager, old);
            }
            for (unsigned i = 0; i < 10; ++i)
                *reinterpret_cast<std::uint32_t*>(stats + ColorOffsets[i]) = materials->Colors[i];
            using Refresh = void(__thiscall*)(void*);
            // This invokes the normal PartStats material listener for the new tree.
            reinterpret_cast<Refresh>(EngineRuntime::RuntimeAddress(0x00F757C0))(reinterpret_cast<void*>(rendering));
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    bool MatchesMappedVisualABI()
    {
        struct Signature { uintptr_t Address; std::uint8_t Bytes[8]; };
        static constexpr Signature signatures[]{
            { 0x00F11950, { 0x51, 0x56, 0x8B, 0xF1, 0x8B, 0x46, 0x1C, 0x57 } },
            { 0x00F1DA50, { 0x83, 0xEC, 0x0C, 0x56, 0x8B, 0xF1, 0x8B, 0x46 } },
            { 0x00F757C0, { 0x83, 0xEC, 0x08, 0x55, 0x56, 0x8B, 0xF1, 0x83 } },
            { 0x00F3DBD0, { 0x83, 0xEC, 0x08, 0x56, 0x8B, 0xF1, 0x8B, 0x46 } },
            { 0x00CCC6C0, { 0x8A, 0x44, 0x24, 0x04, 0x53, 0x55, 0x8B, 0x2D } },
            { 0x00CCC730, { 0x8A, 0x44, 0x24, 0x04, 0x53, 0x55, 0x8B, 0x2D } },
            { 0x00CCC7A0, { 0x83, 0xEC, 0x10, 0x53, 0x55, 0x56, 0x8B, 0xE9 } },
            { 0x00CCC940, { 0x83, 0xEC, 0x10, 0x8A, 0x44, 0x24, 0x14, 0x53 } },
            { 0x00D70180, { 0x56, 0x8B, 0xF1, 0x83, 0xBE, 0x14, 0x02, 0x00 } },
            { 0x00A6FE10, { 0x0F, 0xB7, 0x01, 0x66, 0x83, 0xF8, 0x02, 0x7C } },
            { 0x00A70B80, { 0x83, 0x7C, 0x24, 0x04, 0x00, 0x56, 0x8B, 0xF1 } },
            { 0x00D2DBC7, { 0x56, 0x57, 0x8B, 0x7C, 0x24, 0x14, 0x8B, 0x07 } },
            { 0x00CAE907, { 0x56, 0x8B, 0xF1, 0x83, 0xA6, 0xD0, 0x01, 0x00 } },
            { 0x00CAE977, { 0x56, 0x8B, 0xF1, 0x83, 0x8E, 0xD0, 0x01, 0x00 } },
            { 0x00A71D60, { 0x53, 0x8B, 0x5C, 0x24, 0x0C, 0x56, 0x8B, 0xF1 } },
        };
        for (const auto& signature : signatures)
        {
            std::uint8_t actual[8]{};
            if (!EngineRuntime::ReadBytes(EngineRuntime::RuntimeAddress(signature.Address), actual, sizeof(actual)) ||
                std::memcmp(actual, signature.Bytes, sizeof(actual))) return false;
        }
        return true;
    }
    bool IsRendering(uintptr_t component)
    {
        uintptr_t vtable = 0;
        return EngineRuntime::IsActiveComponent(component) && EngineRuntime::Read(component, vtable) &&
            vtable == EngineRuntime::RuntimeAddress(0x017560E4);
    }
    bool SaveNative(uintptr_t rendering, Archive* stream)
    {
        __try
        {
            using Save = void(__thiscall*)(void*, void*, void*);
            reinterpret_cast<Save>(EngineRuntime::RuntimeAddress(0x00F11950))(
                reinterpret_cast<void*>(rendering), stream, nullptr);
            return stream->Depth == 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    bool CheckCaptureTree(std::uint32_t handle, unsigned depth, unsigned& nodes,
        std::set<std::uint32_t>& active)
    {
        if (handle < 2) return true;
        if (depth > 16 || ++nodes > 64 || !active.insert(handle).second) return false;
        uintptr_t manager = 0, table = 0, actor = 0, children = 0;
        std::uint32_t capacity = 0, count = 0;
        if (!EngineRuntime::Read(EngineRuntime::RuntimeAddress(0x019FDF54), manager) || !manager ||
            !EngineRuntime::Read(manager + 0xC8, capacity) || handle >= capacity ||
            !EngineRuntime::Read(manager + 0xC4, table) || !table ||
            !EngineRuntime::Read(table + handle * 4, actor) || !actor ||
            !EngineRuntime::Read(actor + 0x28, count) || count > 32 ||
            !EngineRuntime::Read(actor + 0x24, children) || (count && !children)) return false;
        for (std::uint32_t i = 0; i < count; ++i)
        {
            std::uint32_t child = 0;
            if (!EngineRuntime::Read(children + i * 4, child) ||
                !CheckCaptureTree(child, depth + 1, nodes, active)) return false;
        }
        active.erase(handle); return true;
    }
    // The render actor behind PartRendering+9C (manager 19FDF54, table +C4).
    uintptr_t RenderRoot(uintptr_t rendering)
    {
        std::uint32_t handle = 0, capacity = 0; uintptr_t manager = 0, table = 0, actor = 0;
        return EngineRuntime::Read(rendering + 0x9C, handle) && handle >= 2 &&
            EngineRuntime::Read(EngineRuntime::RuntimeAddress(0x019FDF54), manager) && manager &&
            EngineRuntime::Read(manager + 0xC8, capacity) && handle < capacity &&
            EngineRuntime::Read(manager + 0xC4, table) && table &&
            EngineRuntime::Read(table + handle * 4, actor) ? actor : 0;
    }
    bool LoadNative(uintptr_t rendering, Archive* stream)
    {
        const char* stage = "F1DA50 archive load";
        __try
        {
            using Load = void(__thiscall*)(void*, void*);
            using Refresh = void(__thiscall*)(void*);
            const auto previous = RenderRoot(rendering);
            const auto scene = previous ? *reinterpret_cast<const uintptr_t*>(previous + 0x214) : 0;
            const auto shown = previous ? *reinterpret_cast<const std::uint8_t*>(previous + 0x1D5) : 0;
            const auto streamed = previous ? *reinterpret_cast<const std::uint8_t*>(previous + 0x1D6) : 0;
            using Count = void(__thiscall*)(void*, unsigned);
            const auto count = [](uintptr_t function, uintptr_t actor, unsigned amount)
            {
                if (amount) reinterpret_cast<Count>(EngineRuntime::RuntimeAddress(function))(
                    reinterpret_cast<void*>(actor), amount);
            };
            // Same order as the engine before it drops a tree (F6577D, F65786).
            stage = "CCC940/CCC730 release old tree";
            if (previous) { count(0x00CCC940, previous, streamed); count(0x00CCC730, previous, shown); }
            stage = "F1DA50 archive load";
            reinterpret_cast<Load>(EngineRuntime::RuntimeAddress(0x00F1DA50))(
                reinterpret_cast<void*>(rendering), stream);
            if (stream->Offset != stream->Size || stream->Depth) return false;
            // Native PartRendering post-load: bind this actor's owner to the
            // newly created render tree, attach stats callbacks, update location.
            stage = "F757C0 post-load";
            reinterpret_cast<Refresh>(EngineRuntime::RuntimeAddress(0x00F757C0))(
                reinterpret_cast<void*>(rendering));
            stage = "F3DBD0 world transform callback";
            NativeVisualCalls::UpdateWorldTransform(EngineRuntime::RuntimeAddress(0x00F3DBD0),
                reinterpret_cast<void*>(rendering));
            // F1DA50 replaces the render tree, and a new tree is never drawn: it
            // belongs to no scene (actor+214 is null) and its use counts are
            // zero (+1D5 shown, +1D6 streamed; CCC110 hides a part unless both
            // are set, and CCC7A0 is what requests and holds its materials).
            // Spawning does both once, so a copy that changes clothes later
            // needs them again. Attach as FB0201..FB0215 does.
            stage = "D70180 scene attach";
            const auto current = RenderRoot(rendering);
            if (scene && current && !*reinterpret_cast<const uintptr_t*>(current + 0x214))
            {
                using Attach = void(__thiscall*)(void*, uintptr_t, int, std::uint32_t, std::uint32_t);
                reinterpret_cast<Attach>(EngineRuntime::RuntimeAddress(0x00D70180))(
                    reinterpret_cast<void*>(current), scene, 2,
                    *reinterpret_cast<const std::uint32_t*>(EngineRuntime::RuntimeAddress(0x019FEB00)),
                    *reinterpret_cast<const std::uint32_t*>(EngineRuntime::RuntimeAddress(0x019FEB10)));
            }
            stage = "CCC6C0/CCC7A0 use new tree";
            if (current && !*reinterpret_cast<const std::uint8_t*>(current + 0x1D5) &&
                !*reinterpret_cast<const std::uint8_t*>(current + 0x1D6))
            {
                count(0x00CCC6C0, current, shown); count(0x00CCC7A0, current, streamed);
            }
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            Logger::WriteFormat(Logger::Level::Error, "Peer visual native exception stage=%s code=0x%08X",
                stage, static_cast<unsigned>(GetExceptionCode()));
            return false;
        }
    }
    bool ResolveModel(std::uint32_t key)
    {
        uintptr_t assets = 0, manager = 0;
        if (!EngineRuntime::Read(EngineRuntime::RuntimeAddress(0x019F4D80), assets) || !assets ||
            !EngineRuntime::Read(EngineRuntime::RuntimeAddress(0x019FDF54), manager) || !manager)
            return false;
        __try
        {
            using Resolve = int(__thiscall*)(void*, std::uint32_t);
            const int handle = reinterpret_cast<Resolve>(EngineRuntime::RuntimeAddress(0x00A70B80))(
                reinterpret_cast<void*>(assets), key);
            if (handle < 2) { Waiting("unknown model", key, handle, 0); return false; }
            return AssetReady(reinterpret_cast<void*>(manager), handle, "model", key);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    bool ResolveAnimation(uintptr_t assets, std::uint32_t key)
    {
        __try
        {
            using Resolve = int(__thiscall*)(void*, std::uint32_t);
            return reinterpret_cast<Resolve>(EngineRuntime::RuntimeAddress(0x00A70B80))(
                reinterpret_cast<void*>(assets), key) >= 2;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    // Called only after structural validation. Resolve every attached model
    // before touching the existing remote render tree. Keeps going after a
    // missing asset so everything still absent is requested at once.
    bool PreflightActor(CharacterVisualArchive::Cursor& in)
    {
        bool ready = true;
        in.At += 9;
        if (!in.Bytes[in.At++]) return true;
        std::uint32_t key = 0;
        in.Read32(key);
        if (!ResolveModel(key)) ready = false;
        in.At += 9 + 110;
        std::uint32_t animationKey = 0; in.Read32(animationKey);
        if (animationKey)
        {
            uintptr_t assets = 0;
            if (!EngineRuntime::Read(EngineRuntime::RuntimeAddress(0x019F4D44), assets) || !assets ||
                !ResolveAnimation(assets, animationKey)) { Waiting("animation", animationKey, 0, 0); ready = false; }
        }
        std::uint32_t count = 0; in.Read32(count);
        for (std::uint32_t i = 0; i < count; ++i)
            if (!PreflightActor(in)) ready = false;
        return ready;
    }
    bool Serialize(uintptr_t rendering, std::vector<std::uint8_t>& scratch)
    {
        std::uint32_t handle = 0;
        if (!IsRendering(rendering) || !EngineRuntime::Read(rendering + 0x9C, handle) || handle < 2)
            return false;
        unsigned nodes = 0;
        std::set<std::uint32_t> active;
        std::uint32_t overrides = 0;
        if (!EngineRuntime::Read(rendering + 0x90, overrides) || overrides > 128 ||
            !CheckCaptureTree(handle, 0, nodes, active)) return false;
        // Spare bytes protect the native writer's size backpatch if its fixed
        // buffer fills exactly. A full buffer is rejected below.
        scratch.assign(CharacterVisualArchive::MaxBytes + 16, 0);
        std::array<std::uint32_t, 512> chunks{};
        Archive stream{};
        stream.Buffer = scratch.data(); stream.Size = CharacterVisualArchive::MaxBytes;
        stream.Chunks = chunks.data(); stream.Capacity = 256;
        if (!SaveNative(rendering, &stream) || stream.Offset >= stream.Size) return false;
        scratch.resize(stream.Offset);
        return true;
    }
    uintptr_t PartActor(std::uint32_t handle)
    {
        std::uint32_t capacity = 0; uintptr_t manager = 0, table = 0, actor = 0;
        return handle >= 2 && EngineRuntime::Read(EngineRuntime::RuntimeAddress(0x019FDF54), manager) && manager &&
            EngineRuntime::Read(manager + 0xC8, capacity) && handle < capacity &&
            EngineRuntime::Read(manager + 0xC4, table) && table &&
            EngineRuntime::Read(table + handle * 4, actor) ? actor : 0;
    }
    // The engine's own hide (CAE970) and show (CAE900) of a part. Both include
    // everything attached to it, so parents come first.
    void ShowParts(uintptr_t actor, const CharacterVisualArchive::Part& wanted)
    {
        const auto count = *reinterpret_cast<const std::uint32_t*>(actor + 0x28);
        const auto* children = *reinterpret_cast<const std::uint32_t* const*>(actor + 0x24);
        for (std::uint32_t i = 0; i < count && i < wanted.Children.size(); ++i)
        {
            const auto child = PartActor(children[i]);
            if (!child || !wanted.Children[i].Present) continue;
            const bool hidden = (*reinterpret_cast<const std::uint32_t*>(child + 0x1D0) & 4u) != 0;
            using Set = void(__thiscall*)(void*);
            if (hidden != wanted.Children[i].Hidden)
                reinterpret_cast<Set>(EngineRuntime::RuntimeAddress(hidden ? 0x00CAE900 : 0x00CAE970))(reinterpret_cast<void*>(child));
            ShowParts(child, wanted.Children[i]);
        }
    }
    // D2DBC0 puts a part in a place of the body, with the engine's own detach
    // and attach steps; D35050 moves parts with the same two calls.
    bool MoveParts(uintptr_t root, const std::vector<int>& from, const CharacterVisualArchive::Part& wanted)
    {
        __try
        {
            const auto count = *reinterpret_cast<const std::uint32_t*>(root + 0x28);
            const auto* children = *reinterpret_cast<const std::uint32_t* const*>(root + 0x24);
            if (count != from.size() || count > 32) return false;
            std::uint32_t before[32]{};
            for (std::uint32_t i = 0; i < count; ++i) before[i] = children[i];
            using Put = void(__thiscall*)(void*, int, const std::uint32_t*, int);
            const auto put = reinterpret_cast<Put>(EngineRuntime::RuntimeAddress(0x00D2DBC0));
            const std::uint32_t nothing = 0;
            for (std::uint32_t i = 0; i < count; ++i)
                if (before[i] >= 2 && from[i] != static_cast<int>(i)) put(reinterpret_cast<void*>(root), i, &nothing, 0);
            for (std::uint32_t i = 0; i < count; ++i)
                if (from[i] >= 0 && from[i] != static_cast<int>(i)) put(reinterpret_cast<void*>(root), i, &before[from[i]], 0);
            ShowParts(root, wanted);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            Logger::WriteFormat(Logger::Level::Error, "Peer visual part move exception code=0x%08X", static_cast<unsigned>(GetExceptionCode()));
            return false;
        }
    }
    // Last outfit put on each copy, by actor handle.
    std::map<std::uint32_t, std::vector<std::uint8_t>> g_worn;
    // A drawn or sheathed weapon needs no new body. Building one leaves the
    // copy invisible, then unlit and in its rest pose for some frames.
    bool Rearrange(std::uint32_t actorHandle, uintptr_t rendering, const std::vector<std::uint8_t>& bytes)
    {
        const auto worn = g_worn.find(actorHandle);
        if (worn == g_worn.end() || !CharacterVisualArchive::SameOutfit(worn->second, bytes)) return false;
        std::vector<std::uint8_t> raw, now;
        CharacterVisualArchive::Part shown, wanted; std::vector<int> from;
        if (!Serialize(rendering, raw) ||
            !CharacterVisualArchive::Normalize(raw, CharacterVisualRuntime::RenderingTag, true, now) ||
            !CharacterVisualArchive::ReadParts(now, shown) || !CharacterVisualArchive::ReadParts(bytes, wanted) ||
            !CharacterVisualArchive::PlanMoves(shown, wanted, from)) return false;
        const auto root = RenderRoot(rendering);
        if (!root || !MoveParts(root, from, wanted)) return false;
        worn->second = bytes;
        return true;
    }
}
namespace CharacterVisualRuntime
{
    const char* WaitingFor() { return g_waiting; }
    bool Capture(std::vector<std::uint8_t>& output)
    {
        output.clear();
        if (!MatchesMappedVisualABI()) return false;
        const auto object = PositionTracker::GetRuntimeObject();
        if (!PositionTracker::HasPosition() || !EngineRuntime::IsActiveObject(object)) return false;
        std::vector<std::uint8_t> scratch;
        if (!Serialize(EngineRuntime::GetComponent(object, 7), scratch)) return false;
        Materials materials{};
        if (!CaptureMaterials(EngineRuntime::GetComponent(object, 8), &materials) ||
            !CharacterVisualArchive::Normalize(scratch, RenderingTag, true, output) ||
            output.size() + CharacterVisualArchive::MaterialBytes > CharacterVisualArchive::MaxBytes) return false;
        CharacterVisualArchive::Write32(output, CharacterVisualArchive::MaterialTag);
        const auto* data = reinterpret_cast<const std::uint8_t*>(&materials);
        output.insert(output.end(), data, data + sizeof(materials));
        return true;
    }
    bool Apply(std::uint32_t actorHandle, uintptr_t runtime, const std::vector<std::uint8_t>& bytes, bool& rebuilt)
    {
        g_waiting[0] = 0; rebuilt = false;
        if (!MatchesMappedVisualABI()) return false;
        if (!runtime || actorHandle == PositionTracker::GetObjectHandle() ||
            EngineRuntime::ResolveActorHandle(actorHandle) != runtime || !EngineRuntime::IsActiveObject(runtime))
            return false;
        const auto rendering = EngineRuntime::GetComponent(runtime, 7);
        if (!IsRendering(rendering)) return false;
        std::vector<std::uint8_t> checked;
        if (!CharacterVisualArchive::Normalize(bytes, RenderingTag, false, checked)) return false;
        if (Rearrange(actorHandle, rendering, checked)) return true;
        rebuilt = true;
        CharacterVisualArchive::Cursor cursor{ checked, 10 };
        std::uint32_t count = 0; cursor.Read32(count);
        bool ready = true;
        for (std::uint32_t i = 0; i < count; ++i)
        {
            std::uint32_t key = 0; cursor.Read32(key); cursor.At += 4;
            if (key && !ResolveModel(key)) ready = false;
        }
        // A ready snapshot must contain a body, not the serializer's null actor.
        if (cursor.At + 9 >= checked.size() || !checked[cursor.At + 9]) return false;
        if (!PreflightActor(cursor)) ready = false;
        std::uint32_t nativeLength = 0;
        std::memcpy(&nativeLength, checked.data() + 5, 4);
        nativeLength += 9;
        if (checked.size() != nativeLength + CharacterVisualArchive::MaterialBytes) return false;
        Materials materials{}; int textureHandles[3]{};
        std::memcpy(&materials, checked.data() + nativeLength + 4, sizeof(materials));
        const auto stats = EngineRuntime::GetComponent(runtime, 8);
        uintptr_t statsVtable = 0;
        if (!EngineRuntime::Read(stats, statsVtable) || statsVtable != EngineRuntime::RuntimeAddress(0x017562E4) ||
            !ResolveMaterials(&materials, textureHandles) || !ready) return false;
        std::array<std::uint32_t, 512> chunks{};
        void* vtable[2]{ nullptr, reinterpret_cast<void*>(&ReadArchive) };
        Archive stream{};
        stream.Vtable = vtable; stream.Buffer = checked.data();
        stream.Size = nativeLength;
        stream.Chunks = chunks.data(); stream.Capacity = 256;
        const bool applied = LoadNative(rendering, &stream) && ApplyMaterials(stats, rendering, &materials, textureHandles);
        if (applied)
        {
            ReleaseRequested(); g_waiting[0] = 0;
            if (g_worn.size() > 16) g_worn.clear(); // handles of copies that are gone
            g_worn[actorHandle] = std::move(checked);
        }
        return applied;
    }
}
