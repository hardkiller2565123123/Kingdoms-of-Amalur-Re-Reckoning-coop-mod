#include "menu/SessionFeatures.h"
#include "core/Config.h"
#include "engine/EngineRuntime.h"
#include "core/Logger.h"
#include "MinHook.h"
#include "network/NetworkManager.h"
#include "player/PositionTracker.h"
#include "player/RemotePlayerManager.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <WinSock2.h>
#include <WS2tcpip.h>
#include <Windows.h>
#include <iphlpapi.h>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <sstream>
#include <vector>

namespace
{
    constexpr ULONGLONG kPvPRespawnMs = 5000;
    constexpr ULONGLONG kProtectionMs = 3000;
    constexpr float kNearby = 6000.0f;

    // F40700: PartFaction::relation(other): 0 enemy, 1 neutral, 2/3 friend.
    // Every hit test, target search and Lua query goes through it. Component
    // +18 is the owning object handle. Only the pairs (local player, friend's
    // character) are answered here, so guards and creatures see no difference.
    using Relation = int(__thiscall*)(void*, const void*);
    Relation g_relation = nullptr;
    void* g_relationTarget = nullptr;
    std::atomic<std::uint32_t> g_local{ 0 };
    std::atomic<std::uint32_t> g_rivals[16]{};

    bool IsRivalPair(const void* self, const void* other)
    {
        const auto local = g_local.load(std::memory_order_relaxed);
        if (!local || !self || !other) return false;
        const auto otherPart = *reinterpret_cast<const uintptr_t*>(static_cast<const char*>(other) + 4);
        if (!otherPart) return false;
        const auto a = *reinterpret_cast<const std::uint32_t*>(static_cast<const char*>(self) + 0x18);
        const auto b = *reinterpret_cast<const std::uint32_t*>(otherPart + 0x18);
        const auto rival = a == local ? b : b == local ? a : 0;
        if (!rival) return false;
        for (const auto& entry : g_rivals)
            if (entry.load(std::memory_order_relaxed) == rival) return true;
        return false;
    }

    int __fastcall hRelation(void* self, void*, const void* other)
    {
        return IsRivalPair(self, other) ? 0 : g_relation(self, other);
    }

    struct Known { std::string Name; bool Alive = false; unsigned Wins = 0; };
    std::mutex g_mutex;
    std::map<std::uint32_t, Known> g_known;
    std::deque<std::string> g_notices;
    unsigned g_localWins = 0;
    bool g_lastPvP = false;
    std::string g_lastStatus;
    auto g_lastMode = NetworkManager::Mode::Offline;
    ULONGLONG g_defeatedAt = 0, g_protectedUntil = 0;

    void NoticeLocked(const std::string& text)
    {
        Logger::WriteFormat(Logger::Level::Info, "Notice: %s", text.c_str());
        if (!Config::Get().ShowMessages) return;
        if (g_notices.size() >= 8) g_notices.pop_front();
        g_notices.push_back(text);
    }

    std::string NameOf(const NetworkManager::PeerInfo& peer)
    {
        return peer.Snapshot.Vitals.Name[0] ? peer.Snapshot.Vitals.Name : "Player " + std::to_string(peer.PlayerId);
    }
}

namespace SessionFeatures
{
    bool Initialize()
    {
        const auto target = EngineRuntime::RuntimeAddress(0x00F40700);
        const unsigned char expected[]{ 0x83,0xEC,0x14,0x56,0x57,0x8B,0xF9,0x8B,0x87,0x98,0,0,0 };
        unsigned char actual[sizeof(expected)]{};
        if (!EngineRuntime::ReadBytes(target, actual, sizeof(actual)) || std::memcmp(actual, expected, sizeof(actual)) ||
            MH_CreateHook(reinterpret_cast<void*>(target), reinterpret_cast<void*>(&hRelation), reinterpret_cast<void**>(&g_relation)) != MH_OK)
        {
            Logger::Write(Logger::Level::Error, "PvP unavailable: the game's relation check was not recognised");
            return false;
        }
        g_relationTarget = reinterpret_cast<void*>(target);
        if (MH_EnableHook(g_relationTarget) == MH_OK) return true;
        MH_RemoveHook(g_relationTarget); g_relationTarget = nullptr;
        return false;
    }

    void Shutdown()
    {
        g_local.store(0);
        if (g_relationTarget) { MH_DisableHook(g_relationTarget); MH_RemoveHook(g_relationTarget); g_relationTarget = nullptr; }
    }

    // An area goes on loading after its loading screen is gone. Leaving before
    // that is finished crashes the game soon after the next arrival: leaving Ysa
    // did so after 4 and 11 seconds, but not after 23 and 41 (also without a
    // session). A player on foot can hardly do that; "Go to" and "Bring" can.
    constexpr ULONGLONG kAreaSettleMs = 25000;
    std::atomic<ULONGLONG> g_areaSince{0};
    std::atomic<std::uint32_t> g_area{0};
    void WatchArea()
    {
        const auto area = EngineRuntime::GetActorSpaceKey(PositionTracker::GetObjectHandle());
        if (!area || area != g_area.exchange(area) || EngineRuntime::IsLoadingScreenUp()) g_areaSince.store(GetTickCount64());
    }

    void Pump()
    {
        WatchArea();
        const bool pvp = NetworkManager::GetPvP();
        std::uint32_t rivals[16]{}; unsigned count = 0;
        if (pvp)
            for (const auto id : RemotePlayerManager::GetActiveProxyPlayerIds())
                if (count < 16) rivals[count++] = RemotePlayerManager::GetProxyObjectHandle(id);
        g_local.store(0);
        for (unsigned i = 0; i < 16; ++i) g_rivals[i].store(rivals[i]);
        g_local.store(count ? PositionTracker::GetObjectHandle() : 0);

        static ULONGLONG next = 0;
        const auto now = GetTickCount64();
        if (now < next) return;
        next = now + 100;
        const auto mode = NetworkManager::GetMode();
        const auto peers = NetworkManager::GetPeers();
        std::lock_guard<std::mutex> lock(g_mutex);
        if (mode != g_lastMode)
        {
            g_known.clear(); g_localWins = 0; g_defeatedAt = 0; g_lastPvP = pvp; g_lastMode = mode;
        }
        if (mode == NetworkManager::Mode::Offline) return;
        const auto status = NetworkManager::GetStatusText();
        if (status != g_lastStatus)
            for (const char* told : { "You were removed by the host", "Host lost; searching again", "Host connection timed out",
                                      "Host uses a different mod version", "That game is full", "Host disconnected" })
                if (status == told) NoticeLocked(status);
        // A guest already playing alone should know nobody was found.
        static ULONGLONG searchingSince = 0; static bool toldSearching = false;
        const bool searching = mode == NetworkManager::Mode::Client && !NetworkManager::GetLocalPlayerId();
        if (!searching) { searchingSince = 0; toldSearching = false; }
        else if (!searchingSince) searchingSince = now;
        else if (!toldSearching && now - searchingSince > 20000 && PositionTracker::GetObjectHandle())
        {
            toldSearching = true;
            if (status.rfind("Searching", 0) == 0 || status.rfind("Connecting", 0) == 0) NoticeLocked("Your friend's game was not found yet");
        }
        g_lastStatus = status;
        if (pvp != g_lastPvP) { g_lastPvP = pvp; NoticeLocked(pvp ? "PvP is now ON" : "PvP is now OFF"); }
        for (auto it = g_known.begin(); it != g_known.end();)
        {
            bool present = false;
            for (const auto& peer : peers) present |= peer.Connected && peer.PlayerId == it->first;
            if (present) { ++it; continue; }
            if (NetworkManager::GetLocalPlayerId()) NoticeLocked(it->second.Name + " left the game");
            it = g_known.erase(it);
        }
        const auto localId = NetworkManager::GetLocalPlayerId();
        for (const auto& peer : peers)
        {
            // Announce players once their character is in the world and named.
            if (!peer.Connected || !peer.HasSnapshot || !peer.Snapshot.DefinitionHandle || !peer.Snapshot.Vitals.Name[0]) continue;
            const bool alive = peer.Snapshot.Vitals.Health != 0;
            const auto found = g_known.find(peer.PlayerId);
            if (found == g_known.end())
            {
                g_known[peer.PlayerId] = { NameOf(peer), alive, 0 };
                NoticeLocked(NameOf(peer) + " joined the game");
                continue;
            }
            found->second.Name = NameOf(peer);
            if (found->second.Alive && !alive)
            {
                const auto by = peer.Snapshot.DefeatedBy;
                if (by && by == localId) { ++g_localWins; NoticeLocked("You defeated " + found->second.Name); }
                else if (by && g_known.count(by)) { ++g_known[by].Wins; NoticeLocked(g_known[by].Name + " defeated " + found->second.Name); }
                else NoticeLocked(found->second.Name + " has fallen");
            }
            found->second.Alive = alive;
        }
    }

    void OnLocalStrike(std::uint32_t attacker, bool lethal)
    {
        if (!lethal) return;
        NetworkManager::SetLocalDefeatedBy(attacker);
        std::lock_guard<std::mutex> lock(g_mutex);
        g_defeatedAt = GetTickCount64();
        const auto by = g_known.find(attacker);
        if (by != g_known.end()) { ++by->second.Wins; NoticeLocked(by->second.Name + " defeated you"); }
    }

    bool IsProtected()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return GetTickCount64() < g_protectedUntil;
    }

    // One header line, then one line per other player. Names are hex data.
    std::string MenuState()
    {
        const auto settings = Config::Get();
        const auto mode = NetworkManager::GetMode();
        const auto localSpace = EngineRuntime::GetActorSpaceKey(PositionTracker::GetObjectHandle());
        std::ostringstream out;
        std::lock_guard<std::mutex> lock(g_mutex);
        out << (mode == NetworkManager::Mode::Host ? "host" : mode == NetworkManager::Mode::Client ? "client" : "offline")
            << '|' << NetworkManager::GetPvP() << '|' << settings.ShowNames << '|' << settings.ShowMessages << '|' << settings.PvP << '|' << g_localWins << '\n';
        if (mode == NetworkManager::Mode::Offline) return out.str();
        constexpr char hex[] = "0123456789abcdef";
        for (const auto& peer : NetworkManager::GetPeers())
        {
            if (!peer.Connected) continue;
            const char* where = !peer.HasSnapshot || !peer.Snapshot.DefinitionHandle ? "loading" :
                peer.Snapshot.SpaceKey == localSpace ? "here" : "away";
            const auto known = g_known.find(peer.PlayerId);
            out << peer.PlayerId << '|' << where << '|' << peer.Snapshot.Vitals.Health << '|' << peer.Snapshot.Vitals.MaxHealth
                << '|' << peer.PingMs << '|' << (known == g_known.end() ? 0u : known->second.Wins) << '|';
            // A travelling player briefly reports no name; keep the known one.
            const auto name = peer.Snapshot.Vitals.Name[0] || known == g_known.end() ? NameOf(peer) : known->second.Name;
            for (unsigned char c : name) out << hex[c >> 4] << hex[c & 15];
            out << '\n';
        }
        return out.str();
    }

    bool SetOption(const std::string& name, bool value)
    {
        auto settings = Config::Get();
        if (name == "pvp")
        {
            if (NetworkManager::GetMode() == NetworkManager::Mode::Client) return false;
            settings.PvP = value;
            NetworkManager::SetPvP(value);
        }
        else if (name == "names") settings.ShowNames = value;
        else if (name == "messages") settings.ShowMessages = value;
        else return false;
        Config::Set(settings);
        Config::Save();
        return true;
    }

    std::string TakeNotice()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_notices.empty()) return {};
        const auto text = g_notices.front(); g_notices.pop_front();
        return text;
    }

    void ReportPlace(const char* text)
    {
        // Lua prints a 64-bit resource id: stable key, then the constant 0x300.
        const auto value = std::strtoull(text, nullptr, 16);
        if ((value & 0xFFFFFFFFu) == 0x300u) NetworkManager::SetLocalPlace(static_cast<std::uint32_t>(value >> 32));
    }

    Travel BeginTravel(std::uint32_t playerId, std::uint32_t& place)
    {
        place = 0;
        const auto localSpace = EngineRuntime::GetActorSpaceKey(PositionTracker::GetObjectHandle());
        const auto here = PositionTracker::GetPosition();
        for (const auto& peer : NetworkManager::GetPeers())
        {
            if (peer.PlayerId != playerId || !peer.Connected || !peer.HasSnapshot || !peer.Snapshot.DefinitionHandle || !peer.HasTransform) continue;
            const float dx = peer.Position.X - here.X, dy = peer.Position.Y - here.Y, dz = peer.Position.Z - here.Z;
            const bool close = localSpace && peer.Snapshot.SpaceKey == localSpace && dx * dx + dy * dy + dz * dz < kNearby * kNearby;
            if (!close && !peer.Snapshot.Place) return Travel::Unavailable;
            if (!close && GetTickCount64() - g_areaSince.load() < kAreaSettleMs) return Travel::Wait;
            if (!close) place = peer.Snapshot.Place;
            RemotePlayerManager::RequestArrival(playerId);
            Logger::WriteFormat(Logger::Level::Info, "Travelling to player %u (%s)", playerId, close ? "nearby" : "another area");
            return close ? Travel::Near : Travel::Go;
        }
        return Travel::Unavailable;
    }

    bool ShouldRespawn()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_defeatedAt && GetTickCount64() - g_defeatedAt >= kPvPRespawnMs;
    }

    void Respawned()
    {
        NetworkManager::SetLocalDefeatedBy(0);
        std::lock_guard<std::mutex> lock(g_mutex);
        g_defeatedAt = 0;
        g_protectedUntil = GetTickCount64() + kProtectionMs;
    }

    std::string OwnAddress()
    {
        ULONG size = 32 * 1024;
        std::vector<unsigned char> buffer(size);
        auto* list = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
        const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
        if (GetAdaptersAddresses(AF_INET, flags, nullptr, list, &size) != NO_ERROR) return {};
        std::string best; int bestScore = 0;
        for (auto* adapter = list; adapter; adapter = adapter->Next)
        {
            if (adapter->OperStatus != IfOperStatusUp) continue;
            for (auto* unicast = adapter->FirstUnicastAddress; unicast; unicast = unicast->Next)
            {
                const auto* ip = reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr);
                if (!ip || ip->sin_family != AF_INET) continue;
                const auto value = ntohl(ip->sin_addr.s_addr); const auto first = value >> 24;
                if (first == 127 || (value >> 16) == 0xA9FE) continue; // loopback, no network
                const int score = first == 26 ? 3 : first == 25 ? 2 : 1;
                char text[INET_ADDRSTRLEN]{};
                if (score > bestScore && inet_ntop(AF_INET, &ip->sin_addr, text, sizeof(text))) { best = text; bestScore = score; }
            }
        }
        return best;
    }

    std::string ClipboardAddress()
    {
        std::string text;
        if (!OpenClipboard(nullptr)) return text;
        if (const auto data = GetClipboardData(CF_TEXT))
            if (const auto* bytes = static_cast<const char*>(GlobalLock(data)))
            {
                text.assign(bytes, strnlen_s(bytes, 64)); GlobalUnlock(data);
            }
        CloseClipboard();
        while (!text.empty() && isspace(static_cast<unsigned char>(text.back()))) text.pop_back();
        while (!text.empty() && isspace(static_cast<unsigned char>(text.front()))) text.erase(text.begin());
        // Only a plain IPv4 address is offered; anything else on the clipboard
        // is private and never shown.
        unsigned part[4]{}; char rest = 0;
        if (sscanf_s(text.c_str(), "%u.%u.%u.%u%c", &part[0], &part[1], &part[2], &part[3], &rest, 1u) != 4) return {};
        for (const auto p : part) if (p > 255) return {};
        return text.size() <= 15 ? text : std::string();
    }
}
