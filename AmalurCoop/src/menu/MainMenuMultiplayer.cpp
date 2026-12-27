#include "menu/MainMenuMultiplayer.h"
#include "menu/MainMenuScript.h"
#include "engine/EngineRuntime.h"
#include "network/NetworkManager.h"
#include "core/Config.h"
#include "core/Logger.h"
#include "MinHook.h"
#include "player/PositionTracker.h"
#include "player/RemotePlayerManager.h"
#include "world/WorldActorSync.h"
#include "testing/TestCamera.h"
#include "testing/TestClock.h"
#include "menu/SessionFeatures.h"
#include "menu/PauseMenuScript.h"

#include <Windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <mutex>
#include <deque>
#include <sstream>
#include <locale>
#include <cmath>
#include <cctype>
#include <fstream>

namespace
{
    // Verified x86 cdecl ABIs in the mapped koa.exe. 10D5960 (used by the
    // game's script loader) forwards to this five-argument load-buffer API.
    using LoadBuffer = int(__cdecl*)(void*, const void*, const char*, unsigned, const char*);
    using Print = int(__cdecl*)(void*);
    LoadBuffer g_load = nullptr;
    Print g_print = nullptr;
    void* g_loadTarget = nullptr;
    void* g_printTarget = nullptr;
    std::atomic<bool> g_ready{ false };
    enum class Command { None, Host, Join, Leave };
    std::atomic<Command> g_command{ Command::None };
    std::mutex g_labelsMutex;
    std::string g_labels;
    ULONGLONG g_labelsAt = 0;

#ifdef AMALUR_TEST_HOOKS
    // Unattended two-instance tests only (tests/run_game_test.py). Never part of
    // a release: players choose Host or Join and their save themselves.
    std::string TestSetting(const char* name)
    {
        char value[MAX_PATH]{};
        const auto length = GetEnvironmentVariableA(name, value, sizeof(value));
        return length && length < sizeof(value) ? std::string(value, length) : std::string();
    }
    void ProtectSaves();

    // Test console: <dir>\<role>.lua is executed once by the HUD script and
    // removed. Results are logged as "SCENARIO LUA ...".
    std::string TakeTestCommand()
    {
        static const std::string directory = TestSetting("AMALURCOOP_TEST_DIR"), role = TestSetting("AMALURCOOP_AUTOTEST");
        static ULONGLONG next = 0;
        if (directory.empty() || GetTickCount64() < next) return {};
        next = GetTickCount64() + 50;
        const auto file = directory + "\\" + role + ".lua";
        std::ifstream input(file, std::ios::binary);
        if (!input) return {};
        std::ostringstream text; text << input.rdbuf(); input.close();
        DeleteFileA(file.c_str());
        return "--AMALURTEST\n" + text.str();
    }

    int TestRelation(uintptr_t from, std::uint32_t to)
    {
        // F508B0: PartFaction::relation(handle); 0 enemy, 1 neutral, 2/3 friend.
        const auto faction = EngineRuntime::GetComponent(from, 8, true);
        if (!faction) return -1;
        __try { return reinterpret_cast<int(__thiscall*)(void*, std::uint32_t)>(EngineRuntime::RuntimeAddress(0x00F508B0))(reinterpret_cast<void*>(faction), to); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return -2; }
    }
    // How one actor sees every player, and whom it is fighting.
    int TestFlag(uintptr_t address, std::uint32_t handle)
    {
        __try { return reinterpret_cast<bool(__stdcall*)(std::uint32_t)>(EngineRuntime::RuntimeAddress(address))(handle); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    }
    std::string TestSight(std::uint32_t handle)
    {
        const auto actor = EngineRuntime::ResolveActorHandle(handle);
        if (!actor) return "unresolved";
        std::ostringstream out; out << std::hex;
        std::uint32_t value = 0;
        if (const auto body = EngineRuntime::GetComponent(actor, 0, true)) { EngineRuntime::Read(body + 0xBC, value); out << "target=" << value; }
        if (const auto mind = EngineRuntime::GetComponent(actor, 16, true))
            for (const unsigned list : { 0x24u, 0x34u, 0x44u })
            {
                uintptr_t data = 0; std::uint32_t count = 0;
                EngineRuntime::Read(mind + list, data); EngineRuntime::Read(mind + list + 4, count);
                out << " list" << list << "=";
                for (std::uint32_t i = 0; i < count && i < 8; ++i) { EngineRuntime::Read(data + i * 8, value); out << value << ","; }
            }
        const auto describe = [&](const char* name, std::uint32_t player) {
            const auto object = EngineRuntime::ResolveActorHandle(player);
            std::uint32_t flags = 0, hidden = 0; EngineRuntime::Read(object + 0x10C, flags);
            const auto vital = EngineRuntime::GetComponent(object, 1, true); EngineRuntime::Read(vital + 0xF8, hidden);
            out << " | " << name << " " << player << " sees=" << TestRelation(actor, player) << " seen=" << TestRelation(object, handle)
                << " flags=" << flags << " vital=" << hidden << " factions=";
            const auto faction = EngineRuntime::GetComponent(object, 8, true);
            uintptr_t data = 0; std::uint32_t count = 0;
            EngineRuntime::Read(faction + 0x68, data); EngineRuntime::Read(faction + 0x6C, count);
            for (std::uint32_t i = 0; i < count && i < 8; ++i) { EngineRuntime::Read(data + i * 4, value); out << value << ","; }
        };
        out << " lootable=" << TestFlag(0x00E37C10, handle) << " loot=" << TestFlag(0x00E53C60, handle)
            << " ready=" << TestFlag(0x00E37B70, handle);
        describe("self", handle);
        describe("local", PositionTracker::GetObjectHandle());
        for (const auto id : RemotePlayerManager::GetActiveProxyPlayerIds()) describe("copy", RemotePlayerManager::GetProxyObjectHandle(id));
        return out.str();
    }

    // Virtual controller. "pad:<buttons hex> <lx> <ly> <rt> <lt> <ms> [rx] [ry]" queues one step.
    struct PadStep { WORD Buttons = 0; float X = 0, Y = 0, Right = 0, Left = 0; unsigned Milliseconds = 0; float RX = 0, RY = 0; };
    struct PadState { DWORD Packet; WORD Buttons; BYTE Left, Right; SHORT LX, LY, RX, RY; };
    std::mutex g_padMutex;
    std::deque<PadStep> g_pad;
    ULONGLONG g_padEnd = 0;
    DWORD g_padReads = 0;
    DWORD WINAPI TestPad(DWORD user, PadState* state)
    {
        if (user || !state) return ERROR_DEVICE_NOT_CONNECTED;
        *state = {}; state->Packet = ++g_padReads;
        std::lock_guard<std::mutex> lock(g_padMutex);
        const auto now = GetTickCount64();
        while (!g_pad.empty())
        {
            if (!g_padEnd) g_padEnd = now + g_pad.front().Milliseconds;
            if (now < g_padEnd) break;
            g_pad.pop_front(); g_padEnd = 0;
        }
        if (g_pad.empty()) return ERROR_SUCCESS;
        const auto& step = g_pad.front();
        state->Buttons = step.Buttons;
        state->LX = static_cast<SHORT>(step.X * 32767); state->LY = static_cast<SHORT>(step.Y * 32767);
        state->RX = static_cast<SHORT>(step.RX * 32767); state->RY = static_cast<SHORT>(step.RY * 32767);
        state->Right = static_cast<BYTE>(step.Right * 255); state->Left = static_cast<BYTE>(step.Left * 255);
        return ERROR_SUCCESS;
    }
    void DumpTestChunk(const char* bytes, unsigned size, const char* name)
    {
        static const std::string directory = TestSetting("AMALURCOOP_TEST_DUMP");
        static std::atomic<unsigned> count{ 0 };
        if (directory.empty() || !bytes || !size) return;
        // Skip thousands of data tables ("ce", "return {...}"); keep modules.
        if (name && (!std::strcmp(name, "ce") || !std::strncmp(name, "return", 6))) return;
        std::string file = name ? std::string(name).substr(0, 80) : "unnamed";
        for (char& c : file) if (!isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '.') c = '_';
        std::ofstream(directory + "\\" + std::to_string(++count) + "_" + file, std::ios::binary).write(bytes, size);
    }
#endif

    void Append32(std::vector<std::uint8_t>& out, std::uint32_t value)
    {
        out.push_back(static_cast<std::uint8_t>(value >> 24));
        out.push_back(static_cast<std::uint8_t>(value >> 16));
        out.push_back(static_cast<std::uint8_t>(value >> 8));
        out.push_back(static_cast<std::uint8_t>(value));
    }
    void AppendString(std::vector<std::uint8_t>& out, const char* text)
    {
        out.push_back(4); // HKS string constant
        const auto length = std::strlen(text) + 1;
        Append32(out, static_cast<std::uint32_t>(length));
        out.insert(out.end(), text, text + length);
    }
    std::uint32_t ABC(unsigned op, unsigned a, unsigned b, unsigned c)
    { return (op << 25) | (b << 17) | (c << 8) | a; }
    std::uint32_t ABx(unsigned op, unsigned a, unsigned bx)
    { return (op << 25) | (bx << 8) | a; }

    bool PatchMainMenu(const char* buffer, unsigned size, std::vector<std::uint8_t>& out)
    {
        // Exact fingerprints of main_menu and player_hud_bars assets. The current
        // installed game overrides initial_0.pak's version (67 vs 66 functions).
        // Fixed offsets are used only after the entire original chunk matches.
        // No assets are replaced on disk; only these verified chunks are changed.
        if ((size != 56302 && size != 56770 && size != 20671 && size != 20679) || !buffer) return false;
        std::uint32_t hash = 2166136261u;
        for (unsigned i = 0; i < size; ++i) hash = (hash ^ static_cast<unsigned char>(buffer[i])) * 16777619u;
        const bool baseMenu = size == 56302 && hash == 0x1898DF81u;
        const bool updatedMenu = size == 56770 && hash == 0x83744CB7u;
        const bool hud = (size == 20671 && hash == 0x8B74CBB3u) ||
            (size == 20679 && hash == 0x40D16750u);
        if (!baseMenu && !updatedMenu && !hud) return false;
        const char* source = hud ? kMultiplayerHudScript : kMultiplayerMenuScript;
        const unsigned instructions = hud ? 108 : (baseMenu ? 713 : 719);
        const unsigned constants = hud ? 60 : (baseMenu ? 304 : 307);
        const unsigned returnOffset = hud ? 699 : (baseMenu ? 3119 : 3143);
        const unsigned constantsStart = returnOffset + 8;
        const unsigned childrenStart = hud ? 1777 : (baseMenu ? 8013 : 8125);
        out.reserve(size + sizeof(kMultiplayerMenuScript) + 128);
        out.insert(out.end(), buffer, buffer + 267);
        Append32(out, instructions + 7); // replace final RET with 8 instructions
        out.insert(out.end(), buffer + 271, buffer + returnOffset);
        // pcall(loadstring(our_source)): original module runs first; protected
        // patch execution cannot abort the original menu's initialization.
        Append32(out, ABx(85, 0, constants + 4)); // GETGLOBAL_MEM pcall
        Append32(out, ABx(70, 20, constants + 5)); // DATA, reserved memoization constants
        Append32(out, ABx(85, 1, constants)); // GETGLOBAL_MEM loadstring
        Append32(out, ABx(70, 20, constants + 1));
        Append32(out, ABx(25, 2, constants + 3)); // LOADK source
        Append32(out, ABC(2, 1, 2, 2)); // CALL loadstring, one result
        Append32(out, ABC(2, 0, 2, 1)); // CALL pcall, no results
        Append32(out, ABC(9, 0, 1, 0)); // RETURN
        Append32(out, constants + 7);
        out.insert(out.end(), buffer + constantsStart, buffer + childrenStart);
        AppendString(out, "loadstring"); out.push_back(0); out.push_back(0);
        AppendString(out, source);
        AppendString(out, "pcall"); out.push_back(0); out.push_back(0);
        out.insert(out.end(), buffer + childrenStart, buffer + size);
        return true;
    }

    int LoadOwnSource(void* state, const void* settings, const char* bytes, unsigned size, const char* name)
    {
        // 10D434A rejects source when global_State+DC is 2 (secure state).
        // This path is restricted to our exact embedded source. Restore the
        // state mode even on an exception; other game scripts keep their mode.
        auto* global = *reinterpret_cast<std::uint8_t**>(static_cast<std::uint8_t*>(state) + 8);
        auto* mode = reinterpret_cast<unsigned*>(global + 0xDC);
        const unsigned saved = *mode;
        int result = -1;
        __try
        {
            if (saved == 2) *mode = 1;
            result = g_load(state, settings, bytes, size, name);
        }
        __finally { *mode = saved; }
        return result;
    }

    int __cdecl HookLoad(void* state, const void* settings, const char* bytes, unsigned size, const char* name)
    {
#ifdef AMALUR_TEST_HOOKS
        if (bytes && size > 12 && !std::memcmp(bytes, "--AMALURTEST", 12)) return LoadOwnSource(state, settings, bytes, size, name);
#endif
        if (bytes && ((size == sizeof(kMultiplayerMenuScript) - 1 &&
            !std::memcmp(bytes, kMultiplayerMenuScript, size)) ||
            (size == sizeof(kMultiplayerHudScript) - 1 &&
            !std::memcmp(bytes, kMultiplayerHudScript, size)) ||
            (size == sizeof(kPauseMenuScript) - 1 &&
            !std::memcmp(bytes, kPauseMenuScript, size))))
        {
            const int result = LoadOwnSource(state, settings, bytes, size, name);
            Logger::WriteFormat(result ? Logger::Level::Error : Logger::Level::Info,
                "Native Multiplayer: embedded source compiler result=%d", result);
            return result;
        }
#ifdef AMALUR_TEST_HOOKS
        DumpTestChunk(bytes, size, name);
#endif
        std::vector<std::uint8_t> patched;
        if (!PatchMainMenu(bytes, size, patched)) return g_load(state, settings, bytes, size, name);
        Logger::WriteFormat(Logger::Level::Info, "Native Multiplayer: verified menu/HUD chunk patched (%u bytes); waiting for script initialization", size);
        const int result = g_load(state, settings, reinterpret_cast<const char*>(patched.data()), static_cast<unsigned>(patched.size()), name);
        if (result) Logger::WriteFormat(Logger::Level::Error, "Native Multiplayer: patched chunk load failed, result=%d", result);
        return result;
    }

    // Read only one literal string argument; conversion of arbitrary Lua values
    // is deliberately left to the game's original print implementation.
    bool ReadCommand(void* state, char (&command)[512])
    {
        __try
        {
            const auto address = reinterpret_cast<uintptr_t>(state);
            const auto top = *reinterpret_cast<uintptr_t*>(address + 0x24);
            const auto first = *reinterpret_cast<uintptr_t*>(address + 0x28);
            if (!first || top - first != 8 || (*reinterpret_cast<unsigned*>(first) & 15) != 4) return false;
            using ToString = const char*(__cdecl*)(void*, void*, unsigned*);
            unsigned length = 0;
            const char* text = reinterpret_cast<ToString>(EngineRuntime::RuntimeAddress(0x010C01F0))(state, reinterpret_cast<void*>(first), &length);
            if (!text || length >= sizeof(command)) return false;
            std::memcpy(command, text, length); command[length] = 0;
            return std::strncmp(command, "__AmalurCoop:", 13) == 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    int ReturnString(void* state, const std::string& text)
    {
        // AA3340 is the verified push-lstring API: it writes a TValue at L+24
        // and advances the stack by 8. One callback result is returned to Lua.
        using PushString = void(__cdecl*)(void*, const char*, unsigned);
        reinterpret_cast<PushString>(EngineRuntime::RuntimeAddress(0x00AA3340))(state, text.data(), static_cast<unsigned>(text.size()));
        return 1;
    }
    // The script type of a 64-bit resource id is an inline value: tag 0xB in the
    // low four bits of the id, which are always zero (E568F4 masks them off).
    // Low half: 0x300 for a named place, 0xF0 for a live object handle.
    int ReturnResource(void* state, std::uint32_t key, std::uint32_t kind)
    {
        const auto raw = (std::uint64_t(key) << 32) | kind | 0xBu;
        __try
        {
            auto& top = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(state) + 0x24);
            *reinterpret_cast<std::uint64_t*>(top) = raw; top += 8;
            return 1;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    }

    // Requests from the pause menu and HUD scripts. -1: not one of them.
    int SessionCommand(void* state, const char* text)
    {
        const std::string command(text);
        const auto starts = [&](const char* prefix) { return command.rfind(prefix, 0) == 0; };
        if (command == "pausescript") return ReturnString(state, kPauseMenuScript);
        if (command == "menu") return ReturnString(state, SessionFeatures::MenuState());
        if (command == "notice") return ReturnString(state, SessionFeatures::TakeNotice());
        if (command == "respawn") return ReturnString(state, SessionFeatures::ShouldRespawn() ? "1" : "");
        if (command == "respawned") { SessionFeatures::Respawned(); return 0; }
        if (command == "leave") { g_command.store(Command::Leave, std::memory_order_release); return 0; }
        if (starts("kick:")) return ReturnString(state, NetworkManager::Kick(std::strtoul(text + 5, nullptr, 10)) ? "1" : "");
        if (starts("bring:")) return ReturnString(state, NetworkManager::Summon(std::strtoul(text + 6, nullptr, 10)) ? "1" : "");
        if (starts("isfriend:")) // "0x<handle>000000f0"
        {
            const auto handle = static_cast<std::uint32_t>(std::strtoull(text + 9, nullptr, 16) >> 32);
            bool friendly = false;
            for (const auto id : RemotePlayerManager::GetActiveProxyPlayerIds())
                friendly |= handle && RemotePlayerManager::GetProxyObjectHandle(id) == handle;
            return ReturnString(state, friendly ? "1" : "");
        }
        if (command == "summoned") return ReturnString(state, NetworkManager::TakeSummon() ? "1" : "");
        if (starts("place:")) { SessionFeatures::ReportPlace(text + 6); return 0; }
        if (starts("set:") && command.size() > 6)
            return ReturnString(state, SessionFeatures::SetOption(command.substr(4, command.size() - 6), command.back() == '1') ? "1" : "");
        if (starts("goto:"))
        {
            std::uint32_t place = 0;
            switch (SessionFeatures::BeginTravel(std::strtoul(text + 5, nullptr, 10), place))
            {
            case SessionFeatures::Travel::Go: return ReturnResource(state, place, 0x300);
            case SessionFeatures::Travel::Near: return ReturnString(state, "near");
            case SessionFeatures::Travel::Wait: return ReturnString(state, "wait");
            default: return ReturnString(state, "unavailable");
            }
        }
        if (command == "myaddress") return ReturnString(state, SessionFeatures::OwnAddress());
        if (command == "address") return ReturnString(state, Config::Get().ServerAddress);
        if (command == "useclipboard")
        {
            // A new copied address is used; choosing it again returns to the search.
            auto settings = Config::Get();
            auto address = SessionFeatures::ClipboardAddress();
            if (address.empty() || address == settings.ServerAddress) address = "auto";
            strcpy_s(settings.ServerAddress, address.c_str());
            Config::Set(settings); Config::Save();
            return ReturnString(state, address);
        }
        return -1;
    }

    int __cdecl HookPrint(void* state)
    {
        char command[512]{};
        if (!ReadCommand(state, command)) return g_print(state);
        if (std::strncmp(command, "__AmalurCoop:name:", 18) == 0)
        {
            NetworkManager::SetLocalCharacterName(command + 18);
            return 0;
        }
        if (const int handled = SessionCommand(state, command + 13); handled >= 0) return handled;
        if (std::strcmp(command, "__AmalurCoop:labels") == 0)
        {
            std::string labels;
            {
                std::unique_lock<std::mutex> lock(g_labelsMutex, std::try_to_lock);
                if (!lock.owns_lock()) labels = "!";
                else if (GetTickCount64() - g_labelsAt < 500) labels = g_labels;
            }
            return ReturnString(state, labels);
        }
        if (std::strcmp(command, "__AmalurCoop:experience") == 0)
        {
            const auto experience = WorldActorSync::TakeSharedExperience();
            return ReturnString(state, experience ? std::to_string(experience) : std::string());
        }
        if (std::strncmp(command, "__AmalurCoop:error:", 19) == 0)
        {
            Logger::WriteFormat(Logger::Level::Error, "Native Multiplayer script error: %s", command + 19);
            return 0;
        }
        if (std::strcmp(command, "__AmalurCoop:ready") == 0)
        {
            Logger::Write(Logger::Level::Success, "Native Multiplayer button tree initialized: Multiplayer -> Host / Join");
            return 0;
        }
#ifdef AMALUR_TEST_HOOKS
        if (std::strcmp(command, "__AmalurCoop:auto") == 0)
            return ReturnString(state, TestSetting("AMALURCOOP_AUTOTEST"));
        if (std::strcmp(command, "__AmalurCoop:lua") == 0) return ReturnString(state, TakeTestCommand());
        if (std::strncmp(command, "__AmalurCoop:pad:", 17) == 0)
        {
            PadStep step; unsigned buttons = 0;
            if (sscanf_s(command + 17, "%x %f %f %f %f %u %f %f", &buttons, &step.X, &step.Y, &step.Right, &step.Left, &step.Milliseconds, &step.RX, &step.RY) >= 6)
            {
                step.Buttons = static_cast<WORD>(buttons);
                std::lock_guard<std::mutex> lock(g_padMutex); g_pad.push_back(step);
            }
            return 0;
        }
        if (std::strncmp(command, "__AmalurCoop:sight:", 19) == 0)
            return ReturnString(state, TestSight(std::strtoul(command + 19, nullptr, 16)));
        if (std::strcmp(command, "__AmalurCoop:camtick") == 0) { TestCamera::Tick(); return 0; }
        if (std::strncmp(command, "__AmalurCoop:size:", 18) == 0) { unsigned w = 0, h = 0; sscanf_s(command + 18, "%u %u", &w, &h); TestClock::WantWidth = w; TestClock::WantHeight = h; return 0; }
        if (std::strncmp(command, "__AmalurCoop:slow:", 18) == 0) { TestClock::Set(std::atof(command + 18)); return 0; }
        if (std::strncmp(command, "__AmalurCoop:aim:", 17) == 0) { TestCamera::Aim(command + 17); return 0; }
        if (std::strncmp(command, "__AmalurCoop:cam:", 17) == 0) { TestCamera::Set(command + 17); return 0; }
        if (std::strncmp(command, "__AmalurCoop:warp:", 18) == 0)
        {
            float x = 0, y = 0, z = 0; int body = 0;
            if (sscanf_s(command + 18, "%f %f %f %d", &x, &y, &z, &body) >= 3) RemotePlayerManager::TestPlace(x, y, z, body != 0);
            return 0;
        }
        if (std::strncmp(command, "__AmalurCoop:comp:", 18) == 0)
        {
            char text[32]; sprintf_s(text, "%08X", static_cast<unsigned>(EngineRuntime::GetComponent(
                EngineRuntime::ResolveActorHandle(PositionTracker::GetObjectHandle()), std::strtoul(command + 18, nullptr, 10), true)));
            return ReturnString(state, text);
        }
        if (std::strncmp(command, "__AmalurCoop:peek:", 18) == 0)
        {
            unsigned address = 0, count = 0; std::string text;
            if (sscanf_s(command + 18, "%x %u", &address, &count) == 2)
                for (unsigned i = 0; i < count && i < 256; ++i)
                {
                    std::uint32_t word = 0; char part[12];
                    if (!EngineRuntime::Read(address + i * 4, word)) break;
                    sprintf_s(part, "%08X ", word); text += part;
                }
            return ReturnString(state, text);
        }
        if (std::strncmp(command, "__AmalurCoop:poke:", 18) == 0)
        {
            unsigned address = 0, value = 0;
            if (sscanf_s(command + 18, "%x %x", &address, &value) == 2) *reinterpret_cast<volatile unsigned*>(address) = value;
            return 0;
        }
        if (std::strcmp(command, "__AmalurCoop:clock") == 0) return ReturnString(state, std::to_string(GetTickCount64()));
        if (std::strcmp(command, "__AmalurCoop:padreads") == 0) return ReturnString(state, std::to_string(g_padReads));
        if (std::strcmp(command, "__AmalurCoop:slot") == 0)
            return ReturnString(state, TestSetting("AMALURCOOP_TEST_SLOT"));
        if (std::strncmp(command, "__AmalurCoop:note:", 18) == 0)
        {
            Logger::WriteFormat(Logger::Level::Info, "SCENARIO %s", command + 18);
            return 0;
        }
#else
        if (std::strcmp(command, "__AmalurCoop:auto") == 0) return ReturnString(state, "");
#endif
        if (std::strcmp(command, "__AmalurCoop:status") == 0)
            return ReturnString(state, NetworkManager::GetStatusText());
        Command next = Command::None;
        if (std::strcmp(command, "__AmalurCoop:host") == 0) next = Command::Host;
        if (std::strcmp(command, "__AmalurCoop:join") == 0) next = Command::Join;
        if (next == Command::None) return g_print(state);
#ifdef AMALUR_TEST_HOOKS
        ProtectSaves(); // Steam is initialized by the time the menu runs
#endif
        g_command.store(next, std::memory_order_release);
        return ReturnString(state, next == Command::Host ? "Starting host..." : "Connecting...");
    }
    template <std::size_t N>
    bool Matches(uintptr_t address, const std::uint8_t (&expected)[N])
    {
        std::uint8_t actual[N]{};
        return EngineRuntime::ReadBytes(address, actual, N) && !std::memcmp(actual, expected, N);
    }
#ifdef AMALUR_TEST_HOOKS
    // Title-screen "was a button pressed" queries, answered yes in unattended tests.
    bool __fastcall TestSplashInput(void*, void*) { return true; }
    // The game autosaves shortly after loading, through Steam Remote Storage
    // (steam.exe writes the file). A test must never touch the player's saves:
    // report success without writing, and stop if that cannot be guaranteed.
    bool __fastcall TestFileWrite(void*, void*, const char* file, const void*, int size)
    {
        Logger::WriteFormat(Logger::Level::Warning, "Unattended test: save not written: %s (%d bytes)", file ? file : "?", size);
        return true;
    }
    void ProtectSaves()
    {
        static bool done = false;
        if (done || TestSetting("AMALURCOOP_AUTOTEST").empty()) return;
        done = true;
        const auto steam = GetModuleHandleW(L"steam_api.dll");
        const auto find = [steam](const char* name) { return steam ? GetProcAddress(steam, name) : nullptr; };
        const auto create = reinterpret_cast<void*(__cdecl*)(const char*)>(find("SteamInternal_CreateInterface"));
        const auto user = reinterpret_cast<int(__cdecl*)()>(find("SteamAPI_GetHSteamUser"));
        const auto pipe = reinterpret_cast<int(__cdecl*)()>(find("SteamAPI_GetHSteamPipe"));
        const auto get = reinterpret_cast<void*(__cdecl*)(void*, int, int, const char*)>(find("SteamAPI_ISteamClient_GetISteamRemoteStorage"));
        void* storage = nullptr;
        if (create && user && pipe && get)
            if (void* client = create("SteamClient017")) storage = get(client, user(), pipe(), "STEAMREMOTESTORAGE_INTERFACE_VERSION014");
        void* original = nullptr;
        void* target = storage ? **reinterpret_cast<void***>(storage) : nullptr; // FileWrite is the first method
        if (!target || MH_CreateHook(target, reinterpret_cast<void*>(&TestFileWrite), &original) != MH_OK || MH_EnableHook(target) != MH_OK)
        {
            Logger::Write(Logger::Level::Error, "Unattended test: cannot protect saves; stopping");
            TerminateProcess(GetCurrentProcess(), 3);
        }
        Logger::Write(Logger::Level::Info, "Unattended test: save writes disabled");
    }
    void InstallTestHooks()
    {
        if (TestSetting("AMALURCOOP_AUTOTEST").empty()) return;
        const auto xinput = GetModuleHandleW(L"XINPUT1_3.dll");
        void* pad = xinput ? reinterpret_cast<void*>(GetProcAddress(xinput, "XInputGetState")) : nullptr;
        void* realPad = nullptr;
        if (!pad || MH_CreateHook(pad, reinterpret_cast<void*>(&TestPad), &realPad) != MH_OK || MH_EnableHook(pad) != MH_OK)
            Logger::Write(Logger::Level::Error, "Unattended test: virtual controller unavailable");
        for (const auto address : { uintptr_t(0x00EFAE00), uintptr_t(0x00EFAE10) })
        {
            auto* target = reinterpret_cast<void*>(EngineRuntime::RuntimeAddress(address));
            void* original = nullptr;
            if (MH_CreateHook(target, reinterpret_cast<void*>(&TestSplashInput), &original) != MH_OK || MH_EnableHook(target) != MH_OK)
                Logger::Write(Logger::Level::Error, "Unattended test: could not skip the title screen");
        }
        Logger::Write(Logger::Level::Warning, "UNATTENDED TEST MODE (AMALURCOOP_AUTOTEST is set)");
    }
#endif
    void RemoveHooks()
    {
        if (g_loadTarget) { MH_DisableHook(g_loadTarget); MH_RemoveHook(g_loadTarget); }
        if (g_printTarget) { MH_DisableHook(g_printTarget); MH_RemoveHook(g_printTarget); }
        g_loadTarget = g_printTarget = nullptr;
    }
}

namespace MainMenuMultiplayer
{
    void CapturePlayerLabels()
    {
        std::ostringstream output;
        output.imbue(std::locale::classic());
        const auto space = EngineRuntime::GetActorSpaceKey(PositionTracker::GetObjectHandle());
        const auto now = GetTickCount64();
        if (space && Config::Get().ShowNames && NetworkManager::GetMode() != NetworkManager::Mode::Offline)
        {
            constexpr char hex[] = "0123456789abcdef";
            for (const auto& peer : NetworkManager::GetPeers())
            {
                if (!peer.Connected || !peer.HasSnapshot || !peer.HasTransform || peer.Snapshot.SpaceKey != space ||
                    now - peer.LastTransformMs > 1500) continue;
                const auto transform = RemotePlayerManager::GetProxyTransformComponent(peer.PlayerId);
                NetworkManager::Vec3 position{};
                if (!transform || !EngineRuntime::Read(transform + 0x24, position) ||
                    !std::isfinite(position.X) || !std::isfinite(position.Y) || !std::isfinite(position.Z)) continue;
                const auto& v = peer.Snapshot.Vitals;
                output << peer.PlayerId << '|' << position.X << '|' << position.Y << '|' << position.Z + 225.0f
                    << '|' << v.Health << '|' << v.MaxHealth << '|';
                const std::string name = v.Name[0] ? std::string(v.Name) : "Player " + std::to_string(peer.PlayerId);
                for (unsigned char c : name) output << hex[c >> 4] << hex[c & 15];
                output << '\n';
            }
        }
        std::unique_lock<std::mutex> lock(g_labelsMutex, std::try_to_lock);
        if (lock.owns_lock()) { g_labels = output.str(); g_labelsAt = now; }
    }

    bool Initialize()
    {
        if (g_ready.load()) return true;
        const auto load = EngineRuntime::RuntimeAddress(0x010D5860);
        const auto print = EngineRuntime::RuntimeAddress(0x00AA9470);
        const std::uint8_t loadBytes[]{ 0x81, 0xEC, 0x10, 0x01, 0, 0 };
        const std::uint8_t printBytes[]{ 0x83, 0xEC, 0x20, 0x8B, 0x44, 0x24, 0x24 };
        if (!Matches(load, loadBytes) || !Matches(print, printBytes))
        {
            Logger::Write(Logger::Level::Error, "Native Multiplayer: Lua ABI mismatch; menu hooks disabled");
            return false;
        }
        // Record ownership only after creation succeeds. A failed create must
        // not remove a hook that another component already owns.
        if (MH_CreateHook(reinterpret_cast<void*>(print), reinterpret_cast<void*>(&HookPrint), reinterpret_cast<void**>(&g_print)) == MH_OK)
            g_printTarget = reinterpret_cast<void*>(print);
        if (g_printTarget && MH_CreateHook(reinterpret_cast<void*>(load), reinterpret_cast<void*>(&HookLoad), reinterpret_cast<void**>(&g_load)) == MH_OK)
            g_loadTarget = reinterpret_cast<void*>(load);
        if (!g_printTarget || !g_loadTarget ||
            MH_EnableHook(g_printTarget) != MH_OK || MH_EnableHook(g_loadTarget) != MH_OK)
        {
            RemoveHooks();
            Logger::Write(Logger::Level::Error, "Native Multiplayer: could not install Lua hooks");
            return false;
        }
#ifdef AMALUR_TEST_HOOKS
        InstallTestHooks();
#endif
        g_ready.store(true);
        Logger::Write("Native Multiplayer hooks ready; awaiting the verified main_menu asset");
        return true;
    }
    void PumpNetworkCommands()
    {
        const auto command = g_command.exchange(Command::None, std::memory_order_acq_rel);
        if (command == Command::None) return;
        const auto settings = Config::Get();
        if (command == Command::Leave) NetworkManager::Disconnect();
        else if (command == Command::Host) NetworkManager::Host(static_cast<unsigned short>(settings.ServerPort));
        else NetworkManager::Join(settings.ServerAddress, static_cast<unsigned short>(settings.ServerPort));
    }
    void Shutdown()
    {
        g_ready.store(false); g_command.store(Command::None); RemoveHooks();
    }
    bool IsReady() { return g_ready.load(std::memory_order_acquire); }
}
