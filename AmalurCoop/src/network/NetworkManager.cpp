#include "network/NetworkManager.h"
#include "visual/MotionBuffer.h"

#include "core/Config.h"
#include "engine/EngineRuntime.h"
#include "network/LobbyManager.h"
#include "core/Logger.h"
#include "network/NetworkProtocol.h"
#include "visual/CharacterVisualRuntime.h"
#include "visual/CharacterVisualArchive.h"
#include "network/VisualTransfer.h"
#include <map>
#include "player/PositionTracker.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <Windows.h>
#include <iphlpapi.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include <set>
#include <iterator>
#include <cstdlib>

#pragma comment(lib, "Ws2_32.lib")
#pragma comment(lib, "Iphlpapi.lib")
#pragma comment(lib, "Bcrypt.lib")

namespace
{
    using AmalurNet::Packet;
    using AmalurNet::PacketType;

    constexpr std::int64_t kTransformIntervalUs = 30000;
    constexpr std::uint64_t kHelloIntervalMs = 1000;
    constexpr std::uint64_t kHeartbeatIntervalMs = 1000;
    constexpr std::uint64_t kSnapshotIntervalMs = 2000;
    constexpr std::uint64_t kTimeoutMs = 8000;
    constexpr std::uint64_t kDiscoveryExpireMs = 6500;
    constexpr std::uint64_t kHostAnswerMs = 4000;

    constexpr unsigned int kTransformComponentId = 6;
    constexpr unsigned int kActorStateComponentId = 7;
    constexpr unsigned int kComponent15Id = 15;

    struct DiscoveredHostState
    {
        sockaddr_in Address{};
        std::uint32_t Players = 0;
        std::uint32_t MaxPlayers = 0;
        std::uint32_t PingMs = 0;
        std::uint64_t LastSeenMs = 0;
    };

    struct PeerState
    {
        sockaddr_in Address{};
        bool HasAddress = false;
        std::uint32_t PlayerId = 0;
        std::uint32_t LastSequence = 0;
        std::uint32_t LastMotionSequence[8]{};
        bool HasMotionSequence[8]{};
        std::uint64_t ConnectionId = 0;
        std::uint64_t LastTransformMs = 0;
        std::uint64_t LastSeenMs = 0;
        std::uint32_t PingMs = 0;
        bool Connected = false;
        bool HasTransform = false;
        bool HasSnapshot = false;
        NetworkManager::Vec3 Position{};
        std::int64_t CapturedUs = 0, ArrivedUs = 0;
        float Rotation[4]{ 0, 0, 0, 1 };
        bool HasRotation = false;
        NetworkManager::PlayerSnapshot Snapshot{};
        AmalurNet::VisualTransfer VisualPending;
        std::vector<std::uint8_t> VisualBytes;
        std::uint32_t VisualRevision = 0;
        std::map<std::uint32_t, std::uint32_t> VisualAcks;
        std::map<std::uint32_t, std::uint64_t> VisualSent;
        std::set<std::uint32_t> SeenActions;
        std::uint32_t DamageTotal = 0; // host: hits taken by this player's proxy
        std::uint32_t StrikeTotal = 0, StrikeBy = 0; // host: hits by other players
        std::uint32_t Summons = 0; // host: running count of "bring here" requests
    };

    std::mutex g_mutex;
    SOCKET g_socket = INVALID_SOCKET;
    bool g_winsockReady = false;
    std::atomic<NetworkManager::Mode> g_mode{ NetworkManager::Mode::Offline };
    std::atomic<std::uint32_t> g_joinGeneration{ 0 };

    sockaddr_in g_server{};
    bool g_hasServer = false;
    bool g_autoDiscover = false;
    std::string g_status = "Offline";

    std::vector<PeerState> g_peers;
    std::vector<DiscoveredHostState> g_discoveredHosts;
    std::uint64_t g_hostFound = 0;      // automatic search: when a host answered
    std::vector<sockaddr_in> g_searchTargets;
    std::uint64_t g_searchTargetsAt = 0;
    std::deque<NetworkManager::MotionEventPacket> g_motionQueue;
    std::deque<NetworkManager::MotionEventPacket> g_motionOutgoing;
    struct MotionRetry { NetworkManager::MotionEventPacket Event; std::uint64_t Due; unsigned Remaining; };
    std::deque<MotionRetry> g_motionRetries;

    std::vector<NetworkManager::WorldActorObservation> g_worldOutgoing;
    std::map<std::uint32_t, NetworkManager::WorldActorObservation> g_worldLastSent;
    std::map<std::uint32_t, NetworkManager::WorldActorObservation> g_hostWorldActors;
    std::set<std::uint32_t> g_worldRosterKeys;
    std::uint32_t g_worldRosterSpace = 0, g_worldRosterSequence = 0;
    bool g_hasWorldRoster = false;
    std::uint64_t g_nextWorldRoster = 0;
    std::uint64_t g_worldCapturedAt = 0;
    std::uint32_t g_clockSpace = 0, g_clockEncoded = 0;
    std::uint64_t g_clockReceived = 0;
    AmalurNet::QuestJournal g_localJournal, g_hostJournal;
    AmalurNet::QuestJournalTransfer g_journalTransfer;
    bool g_hasLocalJournal = false, g_hasHostJournal = false;
    std::size_t g_journalChunk = 0;
    std::uint64_t g_nextJournalSend = 0;
    std::uint32_t g_journalOwner = 0;

    struct PendingAction { Packet Message; std::uint64_t Created = 0, NextSend = 0; };
    std::deque<PendingAction> g_actionsOutgoing;            // client
    std::deque<NetworkManager::WorldAction> g_actionsReady; // host
    std::uint32_t g_nextActionId = 0;
    std::uint32_t g_damageSeen = 0, g_damagePending = 0;    // client
    std::uint32_t g_strikeSeen = 0, g_strikePending = 0, g_strikeBy = 0;
    std::uint32_t g_summonSeen = 0; bool g_summoned = false; // client
    std::atomic<std::uint32_t> g_rules{ 0 };                // host authored
    std::uint32_t g_localPlace = 0, g_localDefeatedBy = 0;

    void ResetWorldRoster()
    {
        g_actionsOutgoing.clear(); g_actionsReady.clear(); g_nextActionId = 0;
        g_worldRosterKeys.clear(); g_worldRosterSpace = g_worldRosterSequence = 0;
        g_hasWorldRoster = false; g_nextWorldRoster = 0;
        g_clockSpace = g_clockEncoded = 0; g_clockReceived = 0;
        g_localJournal = {}; g_hostJournal = {}; g_journalTransfer = {};
        g_hasLocalJournal = g_hasHostJournal = false; g_journalChunk = 0; g_nextJournalSend = 0;
        g_journalOwner = 0;
    }
    std::size_t g_worldCursor = 0;
    std::uint64_t g_nextWorldSend = 0;
    std::int64_t g_lastTransformCapture = 0;

    std::uint32_t g_localPlayerId = 0;
    std::uint32_t g_nextHostPlayerId = 2;
    std::uint32_t g_sequence = 0;
    std::uint64_t g_sessionId = 0;
    std::uint64_t g_connectionId = 0;
    std::uint32_t g_rosterSequence = 0;
    bool g_hasRoster = false;
    std::set<std::uint32_t> g_rosterIds;
    std::uint64_t g_lastRoster = 0;
    std::vector<std::uint8_t> g_localVisual;
    std::vector<std::uint8_t> g_localAppearanceKey;
    std::vector<std::uint8_t> g_pendingAppearanceKey;
    std::uint32_t g_localVisualRevision = 0;
    std::uint64_t g_lastVisualCapture = 0;
    float g_localRotation[4]{ 0, 0, 0, 1 };
    bool g_hasLocalRotation = false;
    std::deque<std::pair<sockaddr_in, Packet>> g_visualOutgoing;

    std::uint64_t NewConnectionId()
    {
        std::uint64_t value = 0;
        if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&value), sizeof(value),
            BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
            return 0;
        return value;
    }
    std::uint32_t g_serverPingMs = 0;

    NetworkManager::PlayerSnapshot g_localSnapshot{};
    std::string g_localCharacterName;
    std::uint32_t g_characterNameOwner = 0;
    bool g_hasLocalSnapshot = false;
    std::uint32_t g_localSnapshotRevision = 0;

    std::uint64_t g_lastHello = 0;
    std::uint64_t g_lastTransform = 0;
    std::uint64_t g_lastHeartbeat = 0;
    std::uint64_t g_lastSnapshot = 0;
    std::uint64_t g_serverLastSeen = 0;
    std::uint16_t g_port = AmalurNet::DefaultPort;
    std::uint16_t g_localBoundPort = 0;

    std::uint64_t g_packetsSent = 0;
    std::uint64_t g_packetsReceived = 0;
    std::uint64_t g_bytesSent = 0;
    std::uint64_t g_bytesReceived = 0;
    std::uint64_t g_dropped = 0;

    std::uint64_t NowMs()
    {
        return GetTickCount64();
    }

    bool SendTo(const sockaddr_in& to, Packet packet);
    PeerState* FindPeerByAddress(const sockaddr_in& address);
    void SendRosterTo(const sockaddr_in& address);

    bool SameAddress(const sockaddr_in& a, const sockaddr_in& b)
    {
        return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
    }

    std::string AddressText(const sockaddr_in& address)
    {
        char ip[INET_ADDRSTRLEN]{};
        if (!inet_ntop(AF_INET, &address.sin_addr, ip, sizeof(ip)))
            return "unknown";
        return ip;
    }

    bool SameHostEndpoint(const sockaddr_in& a, const sockaddr_in& b)
    {
        return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
    }

    void PruneDiscoveredHosts(std::uint64_t now)
    {
        g_discoveredHosts.erase(
            std::remove_if(g_discoveredHosts.begin(), g_discoveredHosts.end(),
                [now](const DiscoveredHostState& host)
                {
                    return now - host.LastSeenMs > kDiscoveryExpireMs;
                }),
            g_discoveredHosts.end());
    }

    void StoreDiscoveryResponse(const Packet& packet, const sockaddr_in& from)
    {
        const std::uint64_t now = NowMs();
        sockaddr_in endpoint = from;
        if (packet.SenderTick > 0 && packet.SenderTick <= 65535)
            endpoint.sin_port = htons(static_cast<unsigned short>(packet.SenderTick));

        auto it = std::find_if(g_discoveredHosts.begin(), g_discoveredHosts.end(),
            [&endpoint](const DiscoveredHostState& host)
            {
                return SameHostEndpoint(host.Address, endpoint);
            });

        if (it == g_discoveredHosts.end())
        {
            g_discoveredHosts.push_back({});
            it = std::prev(g_discoveredHosts.end());
            it->Address = endpoint;
        }

        it->Players = packet.ParameterA > 0 ? static_cast<std::uint32_t>(packet.ParameterA) : 1u;
        it->MaxPlayers = packet.ParameterB > 0 ? static_cast<std::uint32_t>(packet.ParameterB) : 4u;
        it->PingMs = packet.TimestampMs <= now
            ? static_cast<std::uint32_t>(std::min<std::uint64_t>(9999, now - packet.TimestampMs))
            : 0u;
        it->LastSeenMs = now;
    }

    void ReplyToDiscovery(const Packet& request, const sockaddr_in& from)
    {
        if (g_mode.load(std::memory_order_acquire) != NetworkManager::Mode::Host)
            return;

        Packet response{};
        response.Type = PacketType::DiscoveryResponse;
        response.PlayerId = 1;
        response.Sequence = ++g_sequence;
        response.TimestampMs = request.TimestampMs ? request.TimestampMs : NowMs();
        response.ParameterA = LobbyManager::GetPlayerCount();
        response.ParameterB = LobbyManager::GetMaxPlayers();
        response.SenderTick = g_port;
        SendTo(from, response);
    }

    std::vector<sockaddr_in> BuildDiscoveryTargets(unsigned short port)
    {
        std::vector<sockaddr_in> result;
        std::set<std::uint32_t> addresses;

        auto addTarget = [&](std::uint32_t address)
        {
            if (!addresses.insert(address).second)
                return;

            sockaddr_in target{};
            target.sin_family = AF_INET;
            target.sin_port = htons(port);
            target.sin_addr.s_addr = address;
            result.push_back(target);
        };

        // Limited broadcast plus loopback cover normal LAN and same-PC testing.
        addTarget(htonl(INADDR_BROADCAST));
        addTarget(htonl(INADDR_LOOPBACK));

        // Also send a directed broadcast to every active IPv4 adapter. This is
        // important for Radmin/Hamachi-style virtual adapters where the useful
        // broadcast is often not the machine's default physical adapter.
        ULONG bufferSize = 16 * 1024;
        std::vector<unsigned char> buffer(bufferSize);
        auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
        const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
        ULONG status = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &bufferSize);
        if (status == ERROR_BUFFER_OVERFLOW)
        {
            buffer.resize(bufferSize);
            adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
            status = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &bufferSize);
        }

        if (status == NO_ERROR)
        {
            for (auto* adapter = adapters; adapter; adapter = adapter->Next)
            {
                if (adapter->OperStatus != IfOperStatusUp)
                    continue;

                for (auto* unicast = adapter->FirstUnicastAddress; unicast; unicast = unicast->Next)
                {
                    if (!unicast->Address.lpSockaddr || unicast->Address.lpSockaddr->sa_family != AF_INET)
                        continue;

                    const auto* ipv4 = reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr);
                    const std::uint32_t hostIp = ntohl(ipv4->sin_addr.s_addr);
                    const ULONG prefix = std::min<ULONG>(unicast->OnLinkPrefixLength, 32);
                    const std::uint32_t mask = prefix == 0 ? 0u : (0xFFFFFFFFu << (32 - prefix));
                    const std::uint32_t broadcast = (hostIp & mask) | (~mask);
                    addTarget(htonl(broadcast));
                }
            }
        }

        return result;
    }

    void CloseSocket()
    {
        g_localBoundPort = 0;
        if (g_socket != INVALID_SOCKET)
        {
            closesocket(g_socket);
            g_socket = INVALID_SOCKET;
        }
    }

    bool OpenSocket(unsigned short bindPort)
    {
        CloseSocket();

        g_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (g_socket == INVALID_SOCKET)
            return false;

        BOOL enabled = TRUE;
        setsockopt(g_socket, SOL_SOCKET, SO_BROADCAST,
            reinterpret_cast<const char*>(&enabled), sizeof(enabled));
        // Sharing the port would let two hosts on one PC steal each other's packets.
        if (bindPort)
            setsockopt(g_socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                reinterpret_cast<const char*>(&enabled), sizeof(enabled));

        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        local.sin_port = htons(bindPort);

        if (bind(g_socket, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR)
        {
            CloseSocket();
            return false;
        }

        int localLength = sizeof(local);
        if (getsockname(g_socket, reinterpret_cast<sockaddr*>(&local), &localLength) == SOCKET_ERROR)
        {
            CloseSocket();
            return false;
        }
        g_localBoundPort = ntohs(local.sin_port);

        u_long nonBlocking = 1;
        if (ioctlsocket(g_socket, FIONBIO, &nonBlocking) == SOCKET_ERROR)
        {
            CloseSocket();
            return false;
        }

        return true;
    }

    void ResetSessionState()
    {
        g_server = {};
        g_hasServer = false;
        g_autoDiscover = false;
        g_hostFound = 0;
        g_searchTargets.clear();
        g_peers.clear();
        g_motionQueue.clear();
        g_motionOutgoing.clear();
        g_motionRetries.clear();
        g_worldOutgoing.clear(); g_worldLastSent.clear(); g_hostWorldActors.clear(); g_worldCursor = 0; g_nextWorldSend = 0; ResetWorldRoster();
        g_localPlayerId = 0;
        g_summonSeen = 0; g_summoned = false;
        g_rules.store(0); g_strikeSeen = g_strikePending = g_strikeBy = 0; g_localDefeatedBy = 0;
        g_nextHostPlayerId = 2;
        g_sequence = 0;
        g_sessionId = 0;
        g_connectionId = NewConnectionId();
        g_hasRoster = false;
        g_rosterIds.clear();
        g_rosterSequence = 0;
        g_lastRoster = 0;
        g_localVisual.clear();
        g_localAppearanceKey.clear();
        g_pendingAppearanceKey.clear();
        g_localVisualRevision = 0;
        g_lastVisualCapture = 0;
        g_hasLocalRotation = false;
        g_visualOutgoing.clear();
        g_serverPingMs = 0;
        g_localSnapshot = {};
        g_hasLocalSnapshot = false;
        g_localSnapshotRevision = 0;
        g_lastHello = 0;
        g_lastTransform = 0;
        g_lastHeartbeat = 0;
        g_lastSnapshot = 0;
        g_serverLastSeen = 0;
    }

    bool SendTo(const sockaddr_in& to, Packet packet)
    {
        if (g_socket == INVALID_SOCKET)
            return false;

        packet.MagicValue = AmalurNet::Magic;
        packet.Version = AmalurNet::ProtocolVersion;
        packet.SessionId = g_sessionId;
        if (g_mode.load(std::memory_order_acquire) == NetworkManager::Mode::Host)
        {
            const auto* recipient = FindPeerByAddress(to);
            packet.ConnectionId = recipient ? recipient->ConnectionId : 0;
        }
        else
            packet.ConnectionId = g_connectionId;
        if (!packet.TimestampMs)
            packet.TimestampMs = NowMs();

        std::uint8_t wire[sizeof(Packet)];
        const int size = static_cast<int>(AmalurNet::PackForWire(packet, wire));
        const int sent = sendto(
            g_socket,
            reinterpret_cast<const char*>(wire),
            size,
            0,
            reinterpret_cast<const sockaddr*>(&to),
            sizeof(to));

        if (sent != size)
        {
            ++g_dropped;
            return false;
        }

        ++g_packetsSent;
        g_bytesSent += static_cast<std::uint64_t>(sent);
        return true;
    }

    PeerState* FindPeer(std::uint32_t id)
    {
        for (auto& peer : g_peers)
        {
            if (peer.PlayerId == id)
                return &peer;
        }
        return nullptr;
    }

    PeerState* FindPeerByAddress(const sockaddr_in& address)
    {
        for (auto& peer : g_peers)
        {
            if (peer.HasAddress && SameAddress(peer.Address, address))
                return &peer;
        }
        return nullptr;
    }

    PeerState& GetOrAddPeer(std::uint32_t id)
    {
        if (auto* peer = FindPeer(id))
            return *peer;

        g_peers.push_back({});
        g_peers.back().PlayerId = id;
        return g_peers.back();
    }

    void UpdateLobby()
    {
        std::size_t playerCount = g_localPlayerId ? 1u : 0u;
        for (const auto& peer : g_peers)
        {
            if (peer.Connected && peer.PlayerId != g_localPlayerId)
                ++playerCount;
        }

        LobbyManager::SetPlayerCount(
            static_cast<int>(std::max<std::size_t>(1u, playerCount)));
    }

    bool ResolveEndpoint(const std::string& address, unsigned short port, sockaddr_in& server, bool& autoDiscover)
    {
        server = {};
        server.sin_family = AF_INET;
        server.sin_port = htons(port);

        if (address.empty() || address == "auto")
        {
            server.sin_addr.s_addr = htonl(INADDR_BROADCAST);
            autoDiscover = true;
            return true;
        }

        autoDiscover = false;
        if (inet_pton(AF_INET, address.c_str(), &server.sin_addr) == 1)
        {
            return true;
        }

        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;

        addrinfo* result = nullptr;
        if (getaddrinfo(address.c_str(), nullptr, &hints, &result) != 0 || !result)
            return false;

        server.sin_addr = reinterpret_cast<sockaddr_in*>(result->ai_addr)->sin_addr;
        freeaddrinfo(result);
        return true;
    }

    bool ResolveServer(const std::string& address, unsigned short port)
    {
        g_hasServer = ResolveEndpoint(address, port, g_server, g_autoDiscover);
        return g_hasServer;
    }

    void BroadcastHostPacket(Packet packet, std::uint32_t exceptPlayerId = 0)
    {
        for (const auto& peer : g_peers)
        {
            if (!peer.Connected || !peer.HasAddress || peer.PlayerId == exceptPlayerId)
                continue;
            SendTo(peer.Address, packet);
        }
    }

    bool SendMotionNow(const NetworkManager::MotionEventPacket& event)
    {
        if (!g_localPlayerId) return false;
        Packet packet{};
        packet.Type = PacketType::MotionEvent;
        packet.PlayerId = g_localPlayerId;
        packet.Sequence = ++g_sequence;
        packet.DefinitionHandle = event.SpaceKey;
        packet.MotionHash = event.MotionHash;
        packet.RequestedVariant = event.RequestedVariant;
        packet.ParameterA = event.ParameterA;
        packet.ParameterB = event.ParameterB;
        packet.SenderTick = event.SenderTick;
        packet.PacketSequence = event.PacketSequence; // zero is valid after wraparound
        packet.FlagA = event.FlagA;
        std::memcpy(packet.VisualData, &event.Animation, sizeof(event.Animation));

        if (g_mode.load(std::memory_order_acquire) == NetworkManager::Mode::Host)
        {
            BroadcastHostPacket(packet);
            return true;
        }

        return g_hasServer && SendTo(g_server, packet);
    }

    NetworkManager::PlayerSnapshot BuildLocalSnapshot()
    {
        NetworkManager::PlayerSnapshot snapshot{};
        const uintptr_t object = PositionTracker::GetRuntimeObject();
        if (!object || !EngineRuntime::IsActiveObject(object))
            return snapshot;

        snapshot.DefinitionHandle = PositionTracker::GetDefinitionHandle();
        snapshot.PlayerSetupValue = PositionTracker::GetPlayerSetupValue();
        snapshot.SpaceKey = EngineRuntime::GetActorSpaceKey(PositionTracker::GetObjectHandle());
        EngineRuntime::GetActorHealth(object, snapshot.Vitals.Health, snapshot.Vitals.MaxHealth);

        if (EngineRuntime::GetComponent(object, kTransformComponentId, true))
            snapshot.Flags |= NetworkManager::SnapshotHasTransformComponent;
        if (EngineRuntime::GetComponent(object, kActorStateComponentId, true))
            snapshot.Flags |= NetworkManager::SnapshotHasActorStateComponent;
        if (EngineRuntime::GetComponent(object, kComponent15Id, true))
            snapshot.Flags |= NetworkManager::SnapshotHasComponent15;

        return snapshot;
    }

    bool EnsureLocalSnapshot()
    {
        return g_hasLocalSnapshot;
    }

    Packet MakeSnapshotPacket(std::uint32_t playerId, const NetworkManager::PlayerSnapshot& snapshot)
    {
        Packet packet{};
        packet.Type = PacketType::PlayerSnapshot;
        packet.PlayerId = playerId;
        packet.Sequence = ++g_sequence;
        packet.DefinitionHandle = snapshot.DefinitionHandle;
        packet.PlayerSetupValue = snapshot.PlayerSetupValue;
        packet.SnapshotFlags = snapshot.Flags;
        packet.SnapshotRevision = snapshot.Revision;
        std::memcpy(&packet.ParameterA, &snapshot.SpaceKey, sizeof(snapshot.SpaceKey));
        packet.MotionHash = snapshot.Place; packet.SenderTick = snapshot.DefeatedBy;
        packet.VisualBytes = sizeof(snapshot.Vitals);
        std::memcpy(packet.VisualData, &snapshot.Vitals, sizeof(snapshot.Vitals));
        return packet;
    }

    void SendLocalSnapshotTo(const sockaddr_in& address)
    {
        if (!g_localPlayerId || !EnsureLocalSnapshot())
            return;
        SendTo(address, MakeSnapshotPacket(g_localPlayerId, g_localSnapshot));
    }

    void SendLocalTransformTo(const sockaddr_in& address)
    {
        if (!g_localPlayerId || !PositionTracker::HasPosition())
            return;

        std::int64_t captured = 0;
        const auto position = PositionTracker::GetPosition(captured);
        Packet packet{};
        packet.Type = PacketType::Transform;
        packet.TimestampMs = static_cast<std::uint64_t>(captured); // microseconds in this message
        packet.DefinitionHandle = g_localSnapshot.SpaceKey; // type-specific stable space key
        packet.PlayerId = g_localPlayerId;
        packet.Sequence = ++g_sequence;
        packet.X = position.X;
        packet.Y = position.Y;
        packet.Z = position.Z;
        if (g_hasLocalRotation)
        {
            packet.Reserved |= 1;
            std::memcpy(packet.Rotation, g_localRotation, sizeof(packet.Rotation));
        }
        SendTo(address, packet);
    }

    void SendPeerJoinedTo(const sockaddr_in& address, std::uint32_t playerId)
    {
        Packet joined{};
        joined.Type = PacketType::PeerJoined;
        joined.PlayerId = playerId;
        joined.Sequence = ++g_sequence;
        SendTo(address, joined);
    }

    void SendStoredPeerStateTo(const sockaddr_in& address, const PeerState& peer)
    {
        if (!peer.PlayerId || !peer.Connected)
            return;

        SendPeerJoinedTo(address, peer.PlayerId);

        if (peer.HasSnapshot)
            SendTo(address, MakeSnapshotPacket(peer.PlayerId, peer.Snapshot));

        if (peer.HasTransform)
        {
            Packet transform{};
            transform.Type = PacketType::Transform;
            transform.DefinitionHandle = peer.Snapshot.SpaceKey;
            transform.PlayerId = peer.PlayerId;
            transform.Sequence = peer.LastSequence ? peer.LastSequence : ++g_sequence;
            transform.TimestampMs = static_cast<std::uint64_t>(peer.CapturedUs);
            transform.X = peer.Position.X;
            transform.Y = peer.Position.Y;
            transform.Z = peer.Position.Z;
            if (peer.HasRotation)
            {
                transform.Reserved |= 1;
                std::memcpy(transform.Rotation, peer.Rotation, sizeof(transform.Rotation));
            }
            SendTo(address, transform);
        }

    }

    void QueueMotion(const Packet& packet, PeerState& peer)
    {
        const std::uint32_t sequence = packet.Sequence;
        AmalurNet::AnimationRequest animation{};
        std::memcpy(&animation, packet.VisualData, sizeof(animation));
        const auto track = animation.Track;
        if (track >= 8 || (peer.HasMotionSequence[track] && !AmalurNet::IsNewer(sequence, peer.LastMotionSequence[track])))
        {
            ++g_dropped;
            return;
        }

        peer.LastMotionSequence[track] = sequence;
        peer.HasMotionSequence[track] = true;

        NetworkManager::MotionEventPacket event{};
        event.ActorNetId = packet.PlayerId;
        event.SpaceKey = packet.DefinitionHandle;
        event.MotionHash = packet.MotionHash;
        event.RequestedVariant = packet.RequestedVariant;
        event.ParameterA = packet.ParameterA;
        event.ParameterB = packet.ParameterB;
        event.SenderTick = packet.SenderTick;
        event.PacketSequence = packet.PacketSequence; // animation state serial, independent of transport retries
        event.FlagA = packet.FlagA;
        std::memcpy(&event.Animation, packet.VisualData, sizeof(event.Animation));
        event.ReceivedAtMs = NowMs();

        if (g_motionQueue.size() >= 128)
            g_motionQueue.pop_front();
        g_motionQueue.push_back(event);
    }

    bool ReceiveVisual(const Packet& packet, PeerState& peer)
    {
        if (!packet.VisualRevision) return false;
        if (peer.VisualRevision && packet.VisualRevision != peer.VisualRevision &&
            !AmalurNet::IsNewer(packet.VisualRevision, peer.VisualRevision)) return false;
        if (packet.VisualRevision != peer.VisualRevision)
        {
            if (!peer.VisualPending.Accept(packet)) return false;
            if (!peer.VisualPending.Complete()) return true;
            std::vector<std::uint8_t> validated;
            if (!CharacterVisualArchive::Normalize(peer.VisualPending.Bytes,
                CharacterVisualRuntime::RenderingTag, false, validated))
            {
                peer.VisualPending = {};
                return false;
            }
            std::uint32_t nativeLength = 0;
            std::memcpy(&nativeLength, validated.data() + 5, 4);
            if (validated.size() != nativeLength + 9 + CharacterVisualArchive::MaterialBytes)
            {
                peer.VisualPending = {};
                return false;
            }
            peer.VisualRevision = packet.VisualRevision;
            peer.VisualBytes = std::move(validated);
            peer.VisualPending = {};
        }
        Packet ack{};
        ack.Type = PacketType::VisualAck;
        ack.PlayerId = peer.PlayerId;
        ack.VisualRevision = peer.VisualRevision;
        if (g_mode.load() == NetworkManager::Mode::Host)
            SendTo(peer.Address, ack);
        else
            SendTo(g_server, ack);
        return true;
    }

    void QueueVisual(const sockaddr_in& address, PeerState& recipient, std::uint32_t source,
        std::uint32_t revision, const std::vector<std::uint8_t>& bytes, std::uint64_t now)
    {
        if (!revision || bytes.empty() || recipient.VisualAcks[source] == revision ||
            (recipient.VisualSent.count(source) && now - recipient.VisualSent[source] < 2000)) return;
        const auto count = (bytes.size() + 959) / 960;
        // Bound retained work. Unacknowledged snapshots retry on the next pass.
        if (g_visualOutgoing.size() + count > 4096) return;
        recipient.VisualSent[source] = now;
        for (std::size_t i = 0; i < count; ++i)
        {
            Packet chunk{};
            chunk.Type = PacketType::VisualChunk; chunk.PlayerId = source;
            chunk.VisualRevision = revision; chunk.VisualBytes = static_cast<std::uint32_t>(bytes.size());
            chunk.VisualIndex = static_cast<std::uint16_t>(i); chunk.VisualCount = static_cast<std::uint16_t>(count);
            std::memcpy(chunk.VisualData, bytes.data() + i * 960, std::min<std::size_t>(960, bytes.size() - i * 960));
            g_visualOutgoing.emplace_back(address, chunk);
        }
    }

    void PumpVisuals(std::uint64_t now)
    {
        if (!g_localPlayerId) return;
        if (g_mode.load() == NetworkManager::Mode::Host)
        {
            for (auto& recipient : g_peers)
            {
                QueueVisual(recipient.Address, recipient, 1, g_localVisualRevision, g_localVisual, now);
                for (const auto& source : g_peers)
                    if (source.PlayerId != recipient.PlayerId)
                        QueueVisual(recipient.Address, recipient, source.PlayerId,
                            source.VisualRevision, source.VisualBytes, now);
            }
        }
        else if (auto* host = FindPeer(1))
            QueueVisual(g_server, *host, g_localPlayerId, g_localVisualRevision, g_localVisual, now);
        for (unsigned i = 0; i < 8 && !g_visualOutgoing.empty(); ++i)
        {
            auto job = std::move(g_visualOutgoing.front()); g_visualOutgoing.pop_front();
            if (g_mode.load() == NetworkManager::Mode::Host)
            {
                if (!FindPeerByAddress(job.first) ||
                    (job.second.PlayerId != 1 && !FindPeer(job.second.PlayerId))) continue;
            }
            SendTo(job.first, job.second);
        }
    }

    bool ApplyRemotePacket(const Packet& packet)
    {
        if (!packet.PlayerId || packet.PlayerId == g_localPlayerId)
            return false;

        // Roster membership is authoritative. State cannot resurrect a player
        // after removal or manufacture an unbounded number of peer entries.
        auto* found = FindPeer(packet.PlayerId);
        if (!found || !found->Connected)
            return false;
        auto& peer = *found;
        switch (packet.Type)
        {
        case PacketType::VisualChunk:
            if (!ReceiveVisual(packet, peer)) return false;
            break;
        case PacketType::Transform:
            if (peer.HasSnapshot && (!peer.Snapshot.DefinitionHandle ||
                packet.DefinitionHandle != peer.Snapshot.SpaceKey)) return false;
            if ((peer.HasTransform && !AmalurNet::IsNewer(packet.Sequence, peer.LastSequence)) ||
                !std::isfinite(packet.X) || !std::isfinite(packet.Y) || !std::isfinite(packet.Z))
                return false;
            if (packet.Reserved & ~1u) return false;
            if (packet.Reserved & 1)
            {
                float length = 0;
                for (const float value : packet.Rotation)
                {
                    if (!std::isfinite(value)) return false;
                    length += value * value;
                }
                if (!std::isfinite(length) || length < 0.5f || length > 1.5f) return false;
                for (unsigned i = 0; i < 4; ++i) peer.Rotation[i] = packet.Rotation[i] / std::sqrt(length);
                peer.HasRotation = true;
            }
            // Only the host's own packets carry the damage total.
            if (packet.PlayerId == 1 && g_mode.load() == NetworkManager::Mode::Client)
            {
                const auto step = static_cast<std::int32_t>(packet.PlayerSetupValue - g_damageSeen);
                if (step > 0)
                {
                    g_damagePending += static_cast<std::uint32_t>(step);
                    g_damageSeen = packet.PlayerSetupValue;
                }
                if (AmalurNet::IsNewer(packet.PacketSequence, g_summonSeen)) { g_summonSeen = packet.PacketSequence; g_summoned = true; }
                const auto strike = static_cast<std::int32_t>(packet.SnapshotRevision - g_strikeSeen);
                if (strike > 0)
                {
                    g_strikePending += static_cast<std::uint32_t>(strike);
                    g_strikeSeen = packet.SnapshotRevision; g_strikeBy = packet.SnapshotFlags;
                }
            }
            peer.LastSequence = packet.Sequence;
            peer.Position = { packet.X, packet.Y, packet.Z };
            peer.CapturedUs = static_cast<std::int64_t>(packet.TimestampMs); peer.ArrivedUs = MotionBuffer::Now();
            peer.HasTransform = true;
            peer.LastTransformMs = NowMs();
            break;
        case PacketType::PlayerSnapshot:
        {
            std::uint32_t spaceKey = 0;
            std::memcpy(&spaceKey, &packet.ParameterA, sizeof(spaceKey));
            if (!AmalurNet::ValidPlayerVitals(packet) || !packet.SnapshotRevision || packet.DefinitionHandle == 1 ||
                (!packet.DefinitionHandle && (packet.PlayerSetupValue || packet.SnapshotFlags || spaceKey)) ||
                (packet.SnapshotFlags & ~7u) ||
                (peer.HasSnapshot && packet.SnapshotRevision != peer.Snapshot.Revision &&
                 !AmalurNet::IsNewer(packet.SnapshotRevision, peer.Snapshot.Revision)))
                return false;
            const bool changedSpace = !peer.HasSnapshot || peer.Snapshot.SpaceKey != spaceKey;
            peer.Snapshot = { packet.DefinitionHandle, packet.PlayerSetupValue,
                packet.SnapshotFlags, packet.SnapshotRevision, spaceKey };
            peer.Snapshot.Place = packet.MotionHash; peer.Snapshot.DefeatedBy = packet.SenderTick;
            if (packet.VisualBytes == sizeof(peer.Snapshot.Vitals))
                std::memcpy(&peer.Snapshot.Vitals, packet.VisualData, sizeof(peer.Snapshot.Vitals));
            peer.HasSnapshot = true;
            if (!packet.DefinitionHandle || changedSpace)
            {
                peer.HasTransform = false; peer.HasRotation = false; peer.LastTransformMs = 0;
                g_motionQueue.erase(std::remove_if(g_motionQueue.begin(), g_motionQueue.end(),
                    [&peer](const NetworkManager::MotionEventPacket& event)
                    { return event.ActorNetId == peer.PlayerId; }), g_motionQueue.end());
            }
            break;
        }
        case PacketType::MotionEvent:
        {
            const auto seq = packet.Sequence;
            if (!AmalurNet::ValidAnimation(packet)) return false;
            AmalurNet::AnimationRequest animation{};
            std::memcpy(&animation, packet.VisualData, sizeof(animation));
            const auto track = animation.Track;
            if ((peer.HasSnapshot && (!peer.Snapshot.DefinitionHandle ||
                packet.DefinitionHandle != peer.Snapshot.SpaceKey)) ||
                (peer.HasMotionSequence[track] && !AmalurNet::IsNewer(seq, peer.LastMotionSequence[track])))
                return false;
            QueueMotion(packet, peer);
            break;
        }
        default:
            return false;
        }
        peer.LastSeenMs = NowMs();
        return true;
    }

    void PurgePeerMotion(std::uint32_t playerId)
    {
        g_motionQueue.erase(std::remove_if(g_motionQueue.begin(), g_motionQueue.end(),
            [playerId](const NetworkManager::MotionEventPacket& event)
            { return event.ActorNetId == playerId; }), g_motionQueue.end());
    }

    bool ApplyRoster(const Packet& packet)
    {
        if (g_hasRoster && !AmalurNet::IsNewer(packet.Sequence, g_rosterSequence))
            return false;
        std::set<std::uint32_t> ids;
        for (auto id : packet.RosterIds)
            if (id && !ids.insert(id).second)
                return false;
        if (!ids.count(1) || !ids.count(g_localPlayerId))
            return false;
        for (auto it = g_peers.begin(); it != g_peers.end();)
        {
            if (!ids.count(it->PlayerId))
            {
                PurgePeerMotion(it->PlayerId);
                it = g_peers.erase(it);
            }
            else
                ++it;
        }
        for (auto id : ids)
        {
            if (id == g_localPlayerId)
                continue;
            auto& peer = GetOrAddPeer(id);
            peer.Connected = true;
            peer.LastSeenMs = NowMs();
        }
        g_rosterIds = std::move(ids);
        g_rosterSequence = packet.Sequence;
        g_rules.store(packet.SnapshotFlags & AmalurNet::RulePvP);
        g_hasRoster = true;
        UpdateLobby();
        return true;
    }

    void SendHello(std::uint64_t now)
    {
        if (g_mode.load(std::memory_order_acquire) != NetworkManager::Mode::Client ||
            !g_hasServer || g_localPlayerId || now - g_lastHello < kHelloIntervalMs)
        {
            return;
        }

        g_lastHello = now;
        Packet probe{};
        probe.Type = PacketType::DiscoveryRequest;
        probe.Sequence = ++g_sequence;
        probe.TimestampMs = now;
        if (g_autoDiscover)
        {
            // Windows sends 255.255.255.255 through one adapter only, which may
            // be the home network or the VPN. Ask on all of them, then join the
            // one address that answered, so the host never sees us twice.
            if (g_hostFound && now - g_hostFound > kHostAnswerMs) g_hostFound = 0;
            if (!g_hostFound)
            {
                if (g_searchTargets.empty() || now - g_searchTargetsAt > 5000)
                {
                    g_searchTargets = BuildDiscoveryTargets(g_port);
                    g_searchTargetsAt = now;
                }
                for (const auto& target : g_searchTargets) SendTo(target, probe);
                return;
            }
        }
        else SendTo(g_server, probe); // its answer explains a refusal

        Packet packet{};
        packet.Type = PacketType::Hello;
        packet.Sequence = ++g_sequence;
        SendTo(g_server, packet);
    }

    // A host answered while this client is still looking for one.
    void OnHostAnswer(const Packet& packet, const sockaddr_in& from, bool sameVersion)
    {
        if (g_mode.load(std::memory_order_acquire) != NetworkManager::Mode::Client || g_localPlayerId || !g_hasServer) return;
        if (!g_autoDiscover && !SameAddress(from, g_server)) return;
        if (!sameVersion)
        {
            if (!g_hostFound) g_status = "Host uses a different mod version";
            return;
        }
        if (packet.ParameterB > 0 && packet.ParameterA >= packet.ParameterB)
        {
            if (!g_hostFound) g_status = "That game is full";
            return;
        }
        if (!g_autoDiscover || g_hostFound) return;
        g_hostFound = NowMs();
        g_server = from;
        g_lastHello = 0;
        SendHello(g_hostFound);
    }

    void HandleClientPacket(const Packet& packet, const sockaddr_in& from)
    {
        const std::uint64_t now = NowMs();

        if (!g_hasServer ||
            ((!g_autoDiscover || g_localPlayerId) && !SameAddress(from, g_server)) ||
            packet.ConnectionId != g_connectionId || !g_connectionId)
        {
            ++g_dropped;
            return;
        }

        if (packet.Type == PacketType::Welcome)
        {
            if (g_localPlayerId || packet.PlayerId < 2 || !packet.SessionId)
                return;
            g_sessionId = packet.SessionId;
            g_server = from;
            g_hasServer = true;
            g_localPlayerId = packet.PlayerId;
            g_serverLastSeen = now;
            // Only here: area changes keep the connection and its running total.
            g_damageSeen = g_damagePending = 0;
            g_strikeSeen = g_strikePending = g_strikeBy = 0;
            g_summonSeen = 0; g_summoned = false;

            // Player 1 is always the host. Create it immediately so the client
            // has a deterministic remote-player target before the next normal
            // transform tick arrives.
            auto& host = GetOrAddPeer(1);
            host.PlayerId = 1;
            host.Address = from;
            host.HasAddress = true;
            host.Connected = true;
            host.LastSeenMs = now;

            g_status = "Connected as player " + std::to_string(g_localPlayerId);
            Logger::Write(g_status);
            UpdateLobby();

            // Send our player metadata immediately instead of waiting for the
            // periodic snapshot tick.
            SendLocalSnapshotTo(g_server);
            SendLocalTransformTo(g_server);
            return;
        }

        if (!g_localPlayerId || packet.SessionId != g_sessionId)
            return;

        if (packet.Type == PacketType::QuestJournal)
        {
            if (packet.PlayerId != 1 || !g_hasLocalSnapshot || !g_localSnapshot.DefinitionHandle) return;
            AmalurNet::QuestJournal journal;
            if (g_journalTransfer.Accept(packet, journal))
            {
                journal.ReceivedAtMs = now; g_hostJournal = std::move(journal); g_hasHostJournal = true;
                g_serverLastSeen = now;
            }
            return;
        }
        if (packet.Type == PacketType::WorldRoster)
        {
            if (packet.PlayerId != 1 || !g_hasLocalSnapshot ||
                packet.DefinitionHandle != g_localSnapshot.SpaceKey || !AmalurNet::ValidWorldRoster(packet))
            { ++g_dropped; return; }
            if (g_hasWorldRoster && !AmalurNet::IsNewer(packet.Sequence, g_worldRosterSequence)) return;
            std::set<std::uint32_t> keys;
            for (std::size_t i = 0; i < packet.VisualBytes; i += sizeof(std::uint32_t))
            {
                std::uint32_t key = 0; std::memcpy(&key, packet.VisualData + i, sizeof(key));
                keys.insert(key);
            }
            g_worldRosterKeys = std::move(keys);
            g_worldRosterSpace = packet.DefinitionHandle; g_worldRosterSequence = packet.Sequence;
            g_hasWorldRoster = true;
            g_clockSpace = packet.DefinitionHandle;
            g_clockEncoded = packet.SenderTick;
            g_clockReceived = now;
            for (auto it = g_hostWorldActors.begin(); it != g_hostWorldActors.end();)
                if (it->second.SpaceKey == g_worldRosterSpace && !g_worldRosterKeys.count(it->first) &&
                    !AmalurNet::IsNewer(it->second.Sequence, g_worldRosterSequence))
                    it = g_hostWorldActors.erase(it);
                else ++it;
            g_serverLastSeen = now;
            return;
        }

        if (packet.Type == PacketType::WorldActor)
        {
            // HandleClientPacket has already authenticated endpoint, connection,
            // and session. Only host observations for our current space qualify.
            if (packet.PlayerId != 1 || !packet.MotionHash || !packet.DefinitionHandle ||
                !g_hasLocalSnapshot || packet.DefinitionHandle != g_localSnapshot.SpaceKey ||
                !AmalurNet::ValidWorldActor(packet))
            { ++g_dropped; return; }
            if (g_hasWorldRoster && g_worldRosterSpace == packet.DefinitionHandle &&
                !g_worldRosterKeys.count(packet.MotionHash) &&
                !AmalurNet::IsNewer(packet.Sequence, g_worldRosterSequence)) return;
            auto found = g_hostWorldActors.find(packet.MotionHash);
            if (found != g_hostWorldActors.end() && !AmalurNet::IsNewer(packet.Sequence, found->second.Sequence))
                return;
            if (found == g_hostWorldActors.end() && g_hostWorldActors.size() >= 256)
            { ++g_dropped; return; }
            g_hostWorldActors[packet.MotionHash] = {packet.DefinitionHandle, packet.MotionHash,
                {packet.X, packet.Y, packet.Z}, packet.Sequence, now,
                static_cast<std::uint32_t>(packet.ParameterA), static_cast<std::uint32_t>(packet.ParameterB)};
            g_hostWorldActors[packet.MotionHash].CapturedUs = static_cast<std::int64_t>(packet.TimestampMs);
            g_hostWorldActors[packet.MotionHash].ArrivedUs = MotionBuffer::Now();
            g_hostWorldActors[packet.MotionHash].Gateway = static_cast<AmalurNet::GatewayState>(packet.MotionReserved[0]);
            g_hostWorldActors[packet.MotionHash].RuntimeRigKey = packet.PlayerSetupValue;
            g_hostWorldActors[packet.MotionHash].NamedRuntimeActor = (packet.SnapshotFlags & AmalurNet::WorldActorRuntime) != 0;
            g_hostWorldActors[packet.MotionHash].Creature = (packet.SnapshotFlags & AmalurNet::WorldActorCreature) != 0;
            g_hostWorldActors[packet.MotionHash].TypeKey = packet.SnapshotRevision;
            if (packet.RosterIds[15])
            {
                auto& actor = g_hostWorldActors[packet.MotionHash];
                actor.HasFactions = true; actor.FactionCount = packet.RosterIds[15] - 1;
                std::memcpy(actor.Factions, packet.RosterIds, actor.FactionCount * sizeof(std::uint32_t));
            }
            if (packet.VisualBytes == sizeof(AmalurNet::WorldMotionState))
                std::memcpy(&g_hostWorldActors[packet.MotionHash].Motion, packet.VisualData, sizeof(AmalurNet::WorldMotionState));
            if (packet.Reserved & 1)
            {
                auto& actor = g_hostWorldActors[packet.MotionHash];
                float length = 0; for (float v : packet.Rotation) length += v * v;
                for (unsigned i = 0; i < 4; ++i) actor.Rotation[i] = packet.Rotation[i] / std::sqrt(length);
                actor.HasRotation = true;
            }
            g_serverLastSeen = now;
            return;
        }

        if (packet.Type == PacketType::WorldActionAck)
        {
            const auto done = std::find_if(g_actionsOutgoing.begin(), g_actionsOutgoing.end(),
                [&packet](const PendingAction& action) { return action.Message.PacketSequence == packet.PacketSequence; });
            if (done != g_actionsOutgoing.end()) g_actionsOutgoing.erase(done);
            g_serverLastSeen = now;
            return;
        }

        if (packet.Type == PacketType::VisualAck)
        {
            if (packet.PlayerId == g_localPlayerId && packet.VisualRevision == g_localVisualRevision)
                if (auto* host = FindPeer(1)) host->VisualAcks[g_localPlayerId] = packet.VisualRevision;
            return;
        }
        if (packet.Type == PacketType::Roster)
        {
            if (ApplyRoster(packet))
                g_serverLastSeen = now;
            else
                ++g_dropped;
            return;
        }

        if (packet.Type == PacketType::Ping && packet.PlayerId == 1)
        {
            g_serverLastSeen = now;
            Packet pong{};
            pong.Type = PacketType::Pong;
            pong.PlayerId = g_localPlayerId;
            pong.Sequence = packet.Sequence;
            pong.TimestampMs = packet.TimestampMs;
            SendTo(g_server, pong);
            return;
        }

        if (packet.Type == PacketType::Pong && packet.PlayerId == 1)
        {
            g_serverLastSeen = now;
            if (packet.TimestampMs <= now)
            {
                g_serverPingMs = static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(9999, now - packet.TimestampMs));
            }
            return;
        }

        if (packet.Type == PacketType::Goodbye && packet.PlayerId == 1)
        {
            g_localPlayerId = 0;
            g_peers.clear();
            g_motionQueue.clear();
            g_motionOutgoing.clear();
            g_motionRetries.clear();
            g_worldOutgoing.clear(); g_worldLastSent.clear(); g_hostWorldActors.clear(); g_worldCursor = 0; g_nextWorldSend = 0; ResetWorldRoster();
            g_visualOutgoing.clear();
            g_sessionId = 0;
            g_connectionId = NewConnectionId();
            g_hasRoster = false;
            g_hasServer = false;
            g_status = packet.ParameterA == 1 ? "You were removed by the host" : "Host disconnected";
            UpdateLobby();
            return;
        }

        // Roster packets replace the old lossy joined/left notifications.
        if (ApplyRemotePacket(packet))
            g_serverLastSeen = now;
        else
            ++g_dropped;
    }

    void RemoveHostPeer(std::uint32_t playerId)
    {
        auto it = std::find_if(
            g_peers.begin(), g_peers.end(),
            [playerId](const PeerState& peer)
            {
                return peer.PlayerId == playerId;
            });

        if (it == g_peers.end())
            return;

        Packet left{};
        left.Type = PacketType::PlayerLeft;
        left.PlayerId = playerId;
        left.Sequence = ++g_sequence;
        BroadcastHostPacket(left, playerId);

        Logger::WriteFormat(
            Logger::Level::Info,
            "Network peer %u disconnected",
            playerId);

        PurgePeerMotion(playerId);
        g_peers.erase(it);
        for (const auto& remaining : g_peers)
            SendRosterTo(remaining.Address);
        UpdateLobby();
    }

    void SendRosterTo(const sockaddr_in& address)
    {
        Packet roster{};
        roster.Type = PacketType::Roster;
        roster.PlayerId = 1;
        roster.Sequence = ++g_sequence;
        roster.RosterIds[0] = 1;
        roster.SnapshotFlags = g_rules.load();
        std::size_t index = 1;
        for (const auto& peer : g_peers)
            if (peer.Connected && index < AmalurNet::MaxPlayers)
                roster.RosterIds[index++] = peer.PlayerId;
        SendTo(address, roster);
    }

    void SendInitialRosterTo(PeerState& newcomer)
    {
        SendRosterTo(newcomer.Address);
        // The host is always player 1.
        SendPeerJoinedTo(newcomer.Address, g_localPlayerId);
        SendLocalSnapshotTo(newcomer.Address);
        SendLocalTransformTo(newcomer.Address);

        for (const auto& peer : g_peers)
        {
            if (peer.PlayerId == newcomer.PlayerId)
                continue;
            SendStoredPeerStateTo(newcomer.Address, peer);
        }
    }

    // Host: one player's hit on another. The victim's own game applies it.
    bool ApplyStrike(std::uint32_t attacker, std::uint32_t target, std::uint32_t amount, std::uint32_t space)
    {
        if (!(g_rules.load() & AmalurNet::RulePvP) || attacker == target || !amount || !space) return false;
        amount = (std::min)(amount, 1000000u);
        if (target == g_localPlayerId)
        {
            if (g_localSnapshot.SpaceKey != space || !g_localSnapshot.Vitals.Health) return false;
            g_strikePending += amount; g_strikeBy = attacker;
            return true;
        }
        auto* victim = FindPeer(target);
        if (!victim || !victim->Connected || victim->Snapshot.SpaceKey != space || !victim->Snapshot.Vitals.Health) return false;
        victim->StrikeTotal += amount; victim->StrikeBy = attacker;
        return true;
    }

    void HandleHostPacket(Packet packet, const sockaddr_in& from)
    {
        const std::uint64_t now = NowMs();

        if (packet.Type == PacketType::Hello)
        {
            if (!packet.ConnectionId || packet.SessionId || packet.PlayerId)
            {
                ++g_dropped;
                return;
            }
            PeerState* peer = FindPeerByAddress(from);
            // A new challenge at a still-live endpoint cannot evict its owner.
            if (peer && peer->ConnectionId != packet.ConnectionId)
            {
                ++g_dropped;
                return;
            }
            const bool isNewPeer = peer == nullptr;
            if (!peer)
            {
                if (g_peers.size() >= static_cast<std::size_t>(
                    std::clamp(LobbyManager::GetMaxPlayers(), 1, static_cast<int>(AmalurNet::MaxPlayers)) - 1) ||
                    g_nextHostPlayerId < 2)
                {
                    ++g_dropped;
                    return;
                }

                g_peers.push_back({});
                peer = &g_peers.back();
                peer->Address = from;
                peer->HasAddress = true;
                peer->PlayerId = g_nextHostPlayerId++;
                peer->ConnectionId = packet.ConnectionId;
                peer->Connected = true;

                Logger::WriteFormat(
                    Logger::Level::Success,
                    "Network peer %u joined from %s:%u",
                    peer->PlayerId,
                    AddressText(from).c_str(),
                    static_cast<unsigned int>(ntohs(from.sin_port)));
            }

            peer->Connected = true;
            peer->LastSeenMs = now;

            Packet welcome{};
            welcome.Type = PacketType::Welcome;
            welcome.PlayerId = peer->PlayerId;
            welcome.Sequence = ++g_sequence;
            SendTo(peer->Address, welcome);

            if (isNewPeer)
            {
                // Existing clients learn about the newcomer immediately.
                Packet joined{};
                joined.Type = PacketType::PeerJoined;
                joined.PlayerId = peer->PlayerId;
                joined.Sequence = ++g_sequence;
                BroadcastHostPacket(joined, peer->PlayerId);
                for (const auto& existing : g_peers)
                    if (existing.PlayerId != peer->PlayerId)
                        SendRosterTo(existing.Address);
            }

            // The joining client receives the host plus all currently connected
            // peers and their latest known transform/snapshot state right away.
            SendInitialRosterTo(*peer);
            UpdateLobby();
            return;
        }

        PeerState* peer = FindPeerByAddress(from);
        if (!peer || packet.SessionId != g_sessionId ||
            packet.ConnectionId != peer->ConnectionId ||
            (packet.Type != PacketType::VisualAck && packet.PlayerId != peer->PlayerId))
        {
            ++g_dropped;
            return;
        }

        if (packet.Type == PacketType::VisualAck)
        {
            const auto* source = FindPeer(packet.PlayerId);
            const auto revision = packet.PlayerId == 1 ? g_localVisualRevision :
                (source ? source->VisualRevision : 0);
            if (revision && packet.VisualRevision == revision)
                peer->VisualAcks[packet.PlayerId] = revision;
            return;
        }
        if (packet.Type == PacketType::Goodbye)
        {
            const std::uint32_t playerId = peer->PlayerId;
            RemoveHostPeer(playerId);
            return;
        }

        if (packet.Type == PacketType::Ping)
        {
            peer->LastSeenMs = now;
            Packet pong{};
            pong.Type = PacketType::Pong;
            pong.PlayerId = g_localPlayerId;
            pong.Sequence = packet.Sequence;
            pong.TimestampMs = packet.TimestampMs;
            SendTo(peer->Address, pong);
            return;
        }

        if (packet.Type == PacketType::Pong)
        {
            peer->LastSeenMs = now;
            if (packet.TimestampMs <= now)
            {
                peer->PingMs = static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(9999, now - packet.TimestampMs));
            }
            return;
        }

        if (packet.Type == PacketType::WorldAction &&
            packet.FlagA == static_cast<std::uint8_t>(AmalurNet::WorldActionKind::Strike))
        {
            // The two fighters need to share an area; the host may be elsewhere.
            if (!AmalurNet::ValidWorldAction(packet)) { ++g_dropped; return; }
            peer->LastSeenMs = now;
            if (peer->SeenActions.insert(packet.PacketSequence).second)
            {
                if (peer->HasSnapshot && packet.DefinitionHandle == peer->Snapshot.SpaceKey)
                    ApplyStrike(peer->PlayerId, packet.MotionHash, static_cast<std::uint32_t>(packet.ParameterA), packet.DefinitionHandle);
                if (peer->SeenActions.size() > 1024) peer->SeenActions.erase(peer->SeenActions.begin());
            }
            Packet ack{}; ack.Type = PacketType::WorldActionAck; ack.PlayerId = g_localPlayerId;
            ack.Sequence = ++g_sequence; ack.PacketSequence = packet.PacketSequence;
            SendTo(peer->Address, ack);
            return;
        }

        if (packet.Type == PacketType::WorldAction)
        {
            // Not acknowledged when refused, so a request that merely arrived
            // before the peer's snapshot or into a full queue is retried.
            if (!AmalurNet::ValidWorldAction(packet) || !peer->HasSnapshot || !peer->Snapshot.DefinitionHandle ||
                packet.DefinitionHandle != peer->Snapshot.SpaceKey || packet.DefinitionHandle != g_localSnapshot.SpaceKey)
            { ++g_dropped; return; }
            peer->LastSeenMs = now;
            if (!peer->SeenActions.count(packet.PacketSequence))
            {
                if (g_actionsReady.size() >= 256) { ++g_dropped; return; }
                g_actionsReady.push_back({static_cast<AmalurNet::WorldActionKind>(packet.FlagA), packet.DefinitionHandle,
                    packet.MotionHash, static_cast<std::uint32_t>(packet.ParameterA), packet.Reserved != 0, peer->PlayerId});
                peer->SeenActions.insert(packet.PacketSequence);
                // Retries expire after 5 s; 1024 ids comfortably outlast them.
                if (peer->SeenActions.size() > 1024) peer->SeenActions.erase(peer->SeenActions.begin());
            }
            Packet ack{}; ack.Type = PacketType::WorldActionAck; ack.PlayerId = g_localPlayerId;
            ack.Sequence = ++g_sequence; ack.PacketSequence = packet.PacketSequence;
            SendTo(peer->Address, ack);
            return;
        }

        // Clients do not author roster events. The host is authoritative.
        if (packet.Type == PacketType::PeerJoined || packet.Type == PacketType::PlayerLeft)
        {
            ++g_dropped;
            return;
        }

        if (ApplyRemotePacket(packet))
        {
            if (packet.Type != PacketType::VisualChunk)
                BroadcastHostPacket(packet, peer->PlayerId);
        }
        else
            ++g_dropped;
    }

    void SendLocalTransform(std::uint64_t now)
    {
        if (!g_localPlayerId || !PositionTracker::HasPosition()) return;

        std::int64_t captured = 0;
        const auto position = PositionTracker::GetPosition(captured);
        // Paced by when the position was read: the system tick is too coarse.
        // While the game is not updating, the last position is repeated.
        if (captured - g_lastTransformCapture < kTransformIntervalUs && now - g_lastTransform < 500) return;
        g_lastTransformCapture = captured;
        Packet packet{};
        packet.Type = PacketType::Transform;
        packet.TimestampMs = static_cast<std::uint64_t>(captured); // microseconds in this message
        packet.DefinitionHandle = g_localSnapshot.SpaceKey; // type-specific stable space key
        packet.PlayerId = g_localPlayerId;
        packet.Sequence = ++g_sequence;
        packet.X = position.X;
        packet.Y = position.Y;
        packet.Z = position.Z;
        if (g_hasLocalRotation)
        {
            packet.Reserved |= 1;
            std::memcpy(packet.Rotation, g_localRotation, sizeof(packet.Rotation));
        }

        if (g_mode.load(std::memory_order_acquire) == NetworkManager::Mode::Host)
        {
            for (const auto& peer : g_peers)
                if (peer.Connected && peer.HasAddress)
                {
                    packet.PlayerSetupValue = peer.DamageTotal;
                    packet.SnapshotRevision = peer.StrikeTotal; packet.SnapshotFlags = peer.StrikeBy;
                    packet.PacketSequence = peer.Summons;
                    SendTo(peer.Address, packet);
                }
        }
        else if (g_hasServer)
            SendTo(g_server, packet);

        g_lastTransform = now;
    }

    void SendLocalSnapshot(std::uint64_t now)
    {
        if (!g_localPlayerId || now - g_lastSnapshot < kSnapshotIntervalMs || !EnsureLocalSnapshot())
            return;

        Packet packet = MakeSnapshotPacket(g_localPlayerId, g_localSnapshot);
        if (g_mode.load(std::memory_order_acquire) == NetworkManager::Mode::Host)
            BroadcastHostPacket(packet);
        else if (g_hasServer)
            SendTo(g_server, packet);

        g_lastSnapshot = now;
    }

    void SendHeartbeat(std::uint64_t now)
    {
        if (!g_localPlayerId || now - g_lastHeartbeat < kHeartbeatIntervalMs)
            return;

        Packet ping{};
        ping.Type = PacketType::Ping;
        ping.PlayerId = g_localPlayerId;
        ping.Sequence = ++g_sequence;
        ping.TimestampMs = now;

        if (g_mode.load(std::memory_order_acquire) == NetworkManager::Mode::Host)
            BroadcastHostPacket(ping);
        else if (g_hasServer)
            SendTo(g_server, ping);

        g_lastHeartbeat = now;
    }

    void CheckHostTimeouts(std::uint64_t now)
    {
        std::vector<std::uint32_t> expired;
        for (const auto& peer : g_peers)
        {
            if (peer.Connected && now - peer.LastSeenMs > kTimeoutMs)
                expired.push_back(peer.PlayerId);
        }

        for (const std::uint32_t playerId : expired)
            RemoveHostPeer(playerId);
    }
}

namespace NetworkManager
{
    void SetLocalCharacterName(const std::string& name)
    {
        if (name.empty() || name.size() >= sizeof(AmalurNet::PlayerVitals::Name) ||
            !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()), nullptr, 0)) return;
        for (unsigned char c : name) if (c < 32 || c == 127) return;
        const auto owner = PositionTracker::GetObjectHandle();
        if (!owner) return;
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (!lock.owns_lock()) return;
        g_localCharacterName = name; g_characterNameOwner = owner;
    }

    void CaptureLocalSnapshot()
    {
        // Native metadata is sampled at 30 Hz; wire transforms keep their own cadence.
        static ULONGLONG lastMetadataCapture = 0;
        const auto captureNow = GetTickCount64();
        if (lastMetadataCapture && captureNow - lastMetadataCapture < 33) return;
        lastMetadataCapture = captureNow;
        auto current = BuildLocalSnapshot();
        float rotation[4]{};
        const auto transform = PositionTracker::GetTransformComponent();
        bool hasRotation = transform && EngineRuntime::ReadBytes(transform + 0x34, rotation, sizeof(rotation));
        float length = 0;
        for (auto value : rotation) length += value * value;
        hasRotation = hasRotation && std::isfinite(length) && length > 0.5f && length < 1.5f;
        std::vector<std::uint8_t> visual;
        const auto now = NowMs();
        bool capture = false;
        std::uint64_t captureSession = 0, captureConnection = 0;
        {
            std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
            if (!lock.owns_lock()) return;
            captureSession = g_sessionId; captureConnection = g_connectionId;
            capture = g_localPlayerId && now - g_lastVisualCapture >= 300 &&
                std::any_of(g_peers.begin(), g_peers.end(), [](const PeerState& peer) { return peer.Connected; });
            if (capture) g_lastVisualCapture = now;
        }
        std::vector<std::uint8_t> appearanceKey;
        const bool captured = capture && CharacterVisualRuntime::Capture(visual) &&
            CharacterVisualArchive::Normalize(visual, CharacterVisualRuntime::RenderingTag,
                false, appearanceKey, true);
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (!lock.owns_lock()) return;
        if (captureSession != g_sessionId || captureConnection != g_connectionId) return;
        const auto journalOwner = current.DefinitionHandle ? PositionTracker::GetObjectHandle() : 0;
        if (journalOwner != g_journalOwner)
        {
            g_journalOwner = journalOwner;
            g_hasLocalJournal = g_hasHostJournal = false; g_journalTransfer = {};
            g_journalChunk = 0; g_nextJournalSend = 0;
        }
        g_hasLocalRotation = hasRotation;
        if (hasRotation) std::memcpy(g_localRotation, rotation, sizeof(rotation));
        if (captured)
        {
            if (appearanceKey == g_localAppearanceKey) g_pendingAppearanceKey.clear();
            else if (g_localVisual.empty() || appearanceKey == g_pendingAppearanceKey)
            {
                // Initial appearance is immediate. Changes must persist across
                // two captures so transient weapon/visibility transitions do not
                // repeatedly destroy and recreate the remote animation graph.
                g_pendingAppearanceKey.clear();
                g_localAppearanceKey = std::move(appearanceKey);
                g_localVisual = std::move(visual);
                if (!++g_localVisualRevision) ++g_localVisualRevision;
            }
            else
            {
                std::size_t first = 0;
                while (first < appearanceKey.size() && first < g_localAppearanceKey.size() &&
                    appearanceKey[first] == g_localAppearanceKey[first]) ++first;
                Logger::WriteFormat(Logger::Level::Debug,
                    "Appearance candidate waiting for stability: firstDiff=%u oldBytes=%u newBytes=%u",
                    static_cast<unsigned>(first), static_cast<unsigned>(g_localAppearanceKey.size()),
                    static_cast<unsigned>(appearanceKey.size()));
                g_pendingAppearanceKey = std::move(appearanceKey);
            }
        }
        // Publish an explicit not-loaded snapshot instead of silently keeping
        // the last world pose alive while this process loads or returns to menu.
        if (current.DefinitionHandle < 2 || !(current.Flags & SnapshotHasTransformComponent)) current = {};
        if (current.DefinitionHandle && g_characterNameOwner == PositionTracker::GetObjectHandle())
            std::memcpy(current.Vitals.Name, g_localCharacterName.data(), g_localCharacterName.size());
        if (!current.DefinitionHandle) { g_localCharacterName.clear(); g_characterNameOwner = 0; g_localPlace = 0; }
        else { current.Place = g_localPlace; current.DefeatedBy = current.Vitals.Health ? 0 : g_localDefeatedBy; }
        if (!g_hasLocalSnapshot ||
            current.DefinitionHandle != g_localSnapshot.DefinitionHandle ||
            current.PlayerSetupValue != g_localSnapshot.PlayerSetupValue ||
            current.Flags != g_localSnapshot.Flags || current.SpaceKey != g_localSnapshot.SpaceKey ||
            current.Place != g_localSnapshot.Place || current.DefeatedBy != g_localSnapshot.DefeatedBy ||
            std::memcmp(&current.Vitals, &g_localSnapshot.Vitals, sizeof(current.Vitals)))
        {
            if (!++g_localSnapshotRevision)
                ++g_localSnapshotRevision;
            g_lastSnapshot = 0;
        }
        current.Revision = g_localSnapshotRevision;
        g_localSnapshot = current;
        g_hasLocalSnapshot = true;
    }

    void Initialize()
    {
        std::lock_guard<std::mutex> lock(g_mutex);

        WSADATA winsock{};
        g_winsockReady = WSAStartup(MAKEWORD(2, 2), &winsock) == 0;
        if (!g_winsockReady)
        {
            g_status = "Winsock initialization failed";
            return;
        }

        ResetSessionState();
        if (!OpenSocket(0))
        {
            g_status = "UDP socket initialization failed";
            return;
        }

        const Config::Settings settings = Config::Get();
        g_port = static_cast<std::uint16_t>(settings.ServerPort);

        // Ignore legacy AutoConnect settings: entering a session is explicit.
        g_mode.store(Mode::Offline, std::memory_order_release);
        g_status = "Offline - choose Multiplayer Host or Join";

        Logger::Write(g_status);
    }

    void Shutdown()
    {
        std::lock_guard<std::mutex> lock(g_mutex);

        if (g_socket != INVALID_SOCKET && g_localPlayerId)
        {
            Packet goodbye{};
            goodbye.Type = PacketType::Goodbye;
            goodbye.PlayerId = g_localPlayerId;

            // A single lost datagram would leave peers waiting for a timeout.
            for (unsigned copy = 0; copy < 3; ++copy)
            {
                if (g_mode.load(std::memory_order_acquire) == Mode::Host)
                    BroadcastHostPacket(goodbye);
                else if (g_hasServer)
                    SendTo(g_server, goodbye);
            }
        }

        CloseSocket();
        ResetSessionState();
        g_mode.store(Mode::Offline, std::memory_order_release);

        if (g_winsockReady)
        {
            WSACleanup();
            g_winsockReady = false;
        }
    }

    void Update()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_socket == INVALID_SOCKET)
            return;

        // Bound receive work so a busy socket cannot starve heartbeats/game work.
        const auto receiveStart = NowMs();
        for (unsigned int budget = 0; budget < 32 && NowMs() - receiveStart < 2; ++budget)
        {
            Packet packet{};
            std::uint8_t wire[sizeof(Packet)];
            sockaddr_in from{};
            int fromSize = sizeof(from);

            const int received = recvfrom(
                g_socket,
                reinterpret_cast<char*>(wire),
                sizeof(wire),
                0,
                reinterpret_cast<sockaddr*>(&from),
                &fromSize);

            if (received == SOCKET_ERROR)
            {
                const auto error = WSAGetLastError();
                if (error == WSAEMSGSIZE || error == WSAECONNRESET)
                {
                    ++g_dropped;
                    continue;
                }
                if (error != WSAEWOULDBLOCK)
                    g_status = "UDP receive error";
                break;
            }

            // The header is plain in every version, so it can be read first.
            if (received >= 8) std::memcpy(&packet, wire, 8);
            const bool readable = received >= 8 && packet.MagicValue == AmalurNet::Magic &&
                packet.Version == AmalurNet::ProtocolVersion &&
                AmalurNet::UnpackFromWire(wire, static_cast<std::size_t>(received), packet);
            if (!readable ||
                packet.MagicValue != AmalurNet::Magic ||
                packet.Version != AmalurNet::ProtocolVersion)
            {
                ++g_dropped;
                // The first eight bytes are the same in every version: tell the
                // other side why it cannot join instead of staying silent.
                if (received >= 8 && packet.MagicValue == AmalurNet::Magic && packet.Version != AmalurNet::ProtocolVersion)
                {
                    if (packet.Type == PacketType::DiscoveryResponse) OnHostAnswer(packet, from, false);
                    else if (packet.Type == PacketType::Hello || packet.Type == PacketType::DiscoveryRequest)
                        ReplyToDiscovery(Packet{}, from);
                }
                continue;
            }

            ++g_packetsReceived;
            g_bytesReceived += static_cast<std::uint64_t>(received);

            if (packet.Type == PacketType::DiscoveryResponse)
            {
                StoreDiscoveryResponse(packet, from);
                OnHostAnswer(packet, from, true);
                continue;
            }

            if (packet.Type == PacketType::DiscoveryRequest)
            {
                ReplyToDiscovery(packet, from);
                continue;
            }

            if (g_mode.load(std::memory_order_acquire) == Mode::Host)
                HandleHostPacket(packet, from);
            else if (g_mode.load(std::memory_order_acquire) == Mode::Client)
                HandleClientPacket(packet, from);
        }

        const std::uint64_t now = NowMs();
        const Mode mode = g_mode.load(std::memory_order_acquire);

        if (mode == Mode::Client)
        {
            SendHello(now);
            SendLocalTransform(now);
            SendLocalSnapshot(now);
            SendHeartbeat(now);

            if (g_localPlayerId && now - g_serverLastSeen > kTimeoutMs)
            {
                g_localPlayerId = 0;
                g_peers.clear();
                g_motionQueue.clear();
                g_motionOutgoing.clear();
                g_motionRetries.clear();
                g_worldOutgoing.clear(); g_worldLastSent.clear(); g_hostWorldActors.clear(); g_worldCursor = 0; g_nextWorldSend = 0; ResetWorldRoster();
                g_visualOutgoing.clear();
                g_sessionId = 0;
                g_connectionId = NewConnectionId();
                g_hasRoster = false;
                g_rosterIds.clear();
                g_lastHello = 0;
                g_serverPingMs = 0;
                g_hasLocalSnapshot = false;

                if (g_autoDiscover)
                {
                    g_server.sin_addr.s_addr = htonl(INADDR_BROADCAST);
                    g_hostFound = 0;
                    g_status = "Host lost; searching again";
                }
                else
                {
                    g_status = "Host connection timed out";
                }

                UpdateLobby();
            }
        }
        else if (mode == Mode::Host)
        {
            SendLocalTransform(now);
            SendLocalSnapshot(now);
            SendHeartbeat(now);
            CheckHostTimeouts(now);
            if (now - g_lastRoster >= kSnapshotIntervalMs)
            {
                for (auto& peer : g_peers)
                    SendInitialRosterTo(peer);
                g_lastRoster = now;
            }
        }

        for (unsigned sent = 0; sent < 8 && !g_motionOutgoing.empty(); ++sent)
        {
            const auto event = g_motionOutgoing.front(); g_motionOutgoing.pop_front();
            if (event.SpaceKey != g_localSnapshot.SpaceKey) continue;
            SendMotionNow(event);
            if (event.Animation.PlaybackStarted || event.Animation.Stopped)
            {
                if (g_motionRetries.size() >= 64) g_motionRetries.pop_front();
                g_motionRetries.push_back({event, now + 50, 2});
            }
        }
        const auto retryCount = (std::min)(g_motionRetries.size(), std::size_t(16));
        for (std::size_t i = 0; i < retryCount; ++i)
        {
            auto retry = g_motionRetries.front(); g_motionRetries.pop_front();
            if (retry.Event.SpaceKey != g_localSnapshot.SpaceKey ||
                GetTickCount() - retry.Event.SenderTick > 250) continue;
            if (now < retry.Due) { g_motionRetries.push_back(retry); continue; }
            SendMotionNow(retry.Event); // retain animation serial; receiver will not restart it
            if (--retry.Remaining) { retry.Due = now + 50; g_motionRetries.push_back(retry); }
        }
        if (mode == Mode::Host && g_hasLocalJournal && g_hasLocalSnapshot && g_localSnapshot.DefinitionHandle &&
            now >= g_nextJournalSend && now - g_localJournal.ReceivedAtMs <= 3000)
        {
            const auto total = g_localJournal.Records.size() * sizeof(AmalurNet::QuestRecord);
            constexpr auto chunkSize = sizeof(Packet::VisualData);
            const auto count = (std::max)(std::size_t(1), (total + chunkSize - 1) / chunkSize);
            if (g_journalChunk >= count) g_journalChunk = 0;
            Packet p{}; p.Type = PacketType::QuestJournal; p.PlayerId = 1;
            p.Sequence = ++g_sequence; p.SnapshotRevision = g_localJournal.Revision;
            p.DefinitionHandle = g_localJournal.Tracked; p.VisualBytes = static_cast<std::uint32_t>(total);
            p.VisualIndex = static_cast<std::uint16_t>(g_journalChunk); p.VisualCount = static_cast<std::uint16_t>(count);
            const auto offset = g_journalChunk * chunkSize;
            const auto length = (std::min)(chunkSize, total - offset);
            if (length) std::memcpy(p.VisualData, reinterpret_cast<const std::uint8_t*>(g_localJournal.Records.data()) + offset, length);
            BroadcastHostPacket(p);
            if (++g_journalChunk == count) { g_journalChunk = 0; g_nextJournalSend = now + 1000; }
        }
        // A paused render thread or unavailable actor table can stop publishing
        // while UDP continues to run. Re-sending its last census as fresh
        // would keep NPCs pinned to obsolete poses indefinitely.
        if (mode == Mode::Host && !g_worldOutgoing.empty() && now - g_worldCapturedAt > 1500)
        {
            g_worldOutgoing.clear();
            g_worldLastSent.clear();
            g_worldCursor = 0;
            g_nextWorldRoster = 0;
        }
        if (mode == Mode::Host && g_hasLocalSnapshot && g_localSnapshot.SpaceKey && now >= g_nextWorldRoster)
        {
            Packet roster{}; roster.Type = PacketType::WorldRoster; roster.PlayerId = 1;
            roster.Sequence = ++g_sequence; roster.DefinitionHandle = g_localSnapshot.SpaceKey;
            if (g_clockSpace == roster.DefinitionHandle && now - g_clockReceived <= 1500)
                roster.SenderTick = g_clockEncoded;
            for (const auto& actor : g_worldOutgoing)
                if (actor.SpaceKey == roster.DefinitionHandle)
                {
                    std::memcpy(roster.VisualData + roster.VisualBytes, &actor.EntityKey, sizeof(actor.EntityKey));
                    roster.VisualBytes += sizeof(actor.EntityKey);
                }
            BroadcastHostPacket(roster);
            g_nextWorldRoster = now + 250;
        }
        if (mode == Mode::Client && g_localPlayerId && g_hasServer)
        {
            unsigned sent = 0;
            for (auto it = g_actionsOutgoing.begin(); it != g_actionsOutgoing.end();)
            {
                if (now - it->Created > 5000 || it->Message.DefinitionHandle != g_localSnapshot.SpaceKey)
                { it = g_actionsOutgoing.erase(it); continue; }
                if (now >= it->NextSend && sent < 16)
                {
                    it->NextSend = now + 100; ++sent;
                    it->Message.Sequence = ++g_sequence;
                    SendTo(g_server, it->Message);
                }
                ++it;
            }
        }
        if (mode == Mode::Host && now >= g_nextWorldSend)
        {
            unsigned count = 0, examined = 0;
            while (g_worldCursor < g_worldOutgoing.size() && examined++ < AmalurNet::MaxWorldActors && count < 16)
            {
                const auto& actor = g_worldOutgoing[g_worldCursor++];
                if (actor.SpaceKey != g_localSnapshot.SpaceKey) continue;
                bool settled = false;
                const auto previous = g_worldLastSent.find(actor.EntityKey);
                if (previous != g_worldLastSent.end())
                {
                    const auto& old = previous->second;
                    const float delta = std::fabs(old.Position.X-actor.Position.X) + std::fabs(old.Position.Y-actor.Position.Y) + std::fabs(old.Position.Z-actor.Position.Z);
                    if (now-old.ReceivedAtMs < 1000 && old.RuntimeRigKey == actor.RuntimeRigKey && old.TypeKey == actor.TypeKey && old.Creature == actor.Creature && old.NamedRuntimeActor == actor.NamedRuntimeActor && old.SpaceKey == actor.SpaceKey && delta < 0.05f &&
                        old.Gateway == actor.Gateway && old.Health == actor.Health && old.MaxHealth == actor.MaxHealth && old.HasRotation == actor.HasRotation &&
                        (!actor.HasRotation || !std::memcmp(old.Rotation, actor.Rotation, sizeof(actor.Rotation))) &&
                        old.HasFactions == actor.HasFactions && old.FactionCount == actor.FactionCount &&
                        !std::memcmp(old.Factions, actor.Factions, sizeof(actor.Factions)) &&
                        !std::memcmp(&old.Motion, &actor.Motion, sizeof(actor.Motion)))
                    {
                        // One more message once it stops, so nobody lets it slide on.
                        if (old.Settled) continue;
                        settled = true;
                    }
                }
                ++count;
                auto sent = actor; sent.ReceivedAtMs = now; sent.Settled = settled; g_worldLastSent[actor.EntityKey] = sent;
                Packet world{}; world.Type = PacketType::WorldActor; world.PlayerId = 1;
                world.Sequence = ++g_sequence; world.DefinitionHandle = actor.SpaceKey;
                world.MotionHash = actor.EntityKey;
                world.TimestampMs = static_cast<std::uint64_t>(actor.CapturedUs); // microseconds in this message
                world.MotionReserved[0] = static_cast<std::uint8_t>(actor.Gateway);
                world.PlayerSetupValue = actor.RuntimeRigKey;
                world.SnapshotFlags = (actor.NamedRuntimeActor ? AmalurNet::WorldActorRuntime : 0u) |
                    (actor.Creature ? AmalurNet::WorldActorCreature : 0u);
                world.SnapshotRevision = actor.TypeKey;
                if (actor.HasFactions && actor.FactionCount <= AmalurNet::MaxWorldFactions)
                {
                    std::memcpy(world.RosterIds, actor.Factions, actor.FactionCount * sizeof(std::uint32_t));
                    world.RosterIds[15] = actor.FactionCount + 1;
                }
                world.VisualBytes = sizeof(actor.Motion);
                std::memcpy(world.VisualData, &actor.Motion, sizeof(actor.Motion));
                world.X = actor.Position.X; world.Y = actor.Position.Y; world.Z = actor.Position.Z;
                if (actor.MaxHealth)
                {
                    world.FlagA = 1;
                    world.ParameterA = static_cast<std::int32_t>(actor.Health);
                    world.ParameterB = static_cast<std::int32_t>(actor.MaxHealth);
                }
                if (actor.HasRotation)
                {
                    world.Reserved = 1;
                    std::memcpy(world.Rotation, actor.Rotation, sizeof(world.Rotation));
                }
                BroadcastHostPacket(world);
            }
            if (g_worldCursor >= g_worldOutgoing.size())
            { g_worldCursor = 0; g_nextWorldSend = now + 33; }
        }
        for (auto it = g_hostWorldActors.begin(); it != g_hostWorldActors.end();)
            if (now - it->second.ReceivedAtMs > 3000 || it->second.SpaceKey != g_localSnapshot.SpaceKey)
                it = g_hostWorldActors.erase(it);
            else ++it;
        PumpVisuals(now);
        PruneDiscoveredHosts(now);
    }

    bool Host(unsigned short port)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_winsockReady)
            return false;

        ResetSessionState();
        g_port = port;

        if (!OpenSocket(port))
        {
            OpenSocket(0);
            g_mode.store(Mode::Offline, std::memory_order_release);
            g_status = "Could not bind UDP port " + std::to_string(port);
            Logger::Write(Logger::Level::Error, g_status);
            return false;
        }

        g_port = g_localBoundPort; // port 0 asks Windows to choose the listening port
        g_sessionId = NewConnectionId();
        if (!g_sessionId)
        {
            g_mode.store(Mode::Offline, std::memory_order_release);
            g_status = "Could not create session identity";
            return false;
        }
        g_localPlayerId = 1;
        g_rules.store(Config::Get().PvP ? std::uint32_t(AmalurNet::RulePvP) : 0u);
        g_mode.store(Mode::Host, std::memory_order_release);
        g_status = "Hosting in-game on UDP " + std::to_string(g_port);
        UpdateLobby();
        Logger::Write(Logger::Level::Success, g_status);
        return true;
    }

    bool Join(const std::string& address, unsigned short port)
    {
        // DNS can block for seconds; never hold the render-visible state
        // mutex while resolving a hostname. Native menu calls this on worker.
        sockaddr_in server{}; bool autoDiscover = false;
        const bool resolved = ResolveEndpoint(address, port, server, autoDiscover);
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_winsockReady)
            return false;

        ResetSessionState();
        g_port = port;

        if (!OpenSocket(0))
        {
            g_status = "Could not open client UDP socket";
            g_mode.store(Mode::Offline, std::memory_order_release);
            return false;
        }

        if (!resolved)
        {
            g_status = "Invalid host address";
            g_mode.store(Mode::Offline, std::memory_order_release);
            return false;
        }

        g_server = server; g_autoDiscover = autoDiscover; g_hasServer = true;
        ++g_joinGeneration;
        g_mode.store(Mode::Client, std::memory_order_release);
        g_status = g_autoDiscover
            ? "Searching for an AmalurCoop host"
            : "Connecting to " + address + ":" + std::to_string(port);
        Logger::Write(g_status);
        return true;
    }

    void Disconnect()
    {
        std::lock_guard<std::mutex> lock(g_mutex);

        if (g_socket != INVALID_SOCKET && g_localPlayerId)
        {
            Packet goodbye{};
            goodbye.Type = PacketType::Goodbye;
            goodbye.PlayerId = g_localPlayerId;

            // A single lost datagram would leave peers waiting for a timeout.
            for (unsigned copy = 0; copy < 3; ++copy)
            {
                if (g_mode.load(std::memory_order_acquire) == Mode::Host)
                    BroadcastHostPacket(goodbye);
                else if (g_hasServer)
                    SendTo(g_server, goodbye);
            }
        }

        ResetSessionState();
        OpenSocket(0);
        g_mode.store(Mode::Offline, std::memory_order_release);
        g_status = "Disconnected";
        UpdateLobby();
    }

    Mode GetMode()
    {
        return g_mode.load(std::memory_order_acquire);
    }

    std::uint32_t GetJoinGeneration() { return g_joinGeneration.load(std::memory_order_acquire); }

    std::string GetStatusText()
    {
        // Native menu updates and the overlay run on the render thread.
        // Keep their last status while the network worker owns the lock.
        static thread_local std::string cached = "Updating session...";
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (lock.owns_lock()) cached = g_status;
        return cached;
    }

    Stats GetStats()
    {
        static thread_local Stats cached{};
        static thread_local std::uint64_t cachedAt = 0;
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (!lock.owns_lock()) return NowMs() - cachedAt <= 250 ? cached : Stats{};

        Stats stats{};
        stats.PacketsSent = g_packetsSent;
        stats.PacketsReceived = g_packetsReceived;
        stats.BytesSent = g_bytesSent;
        stats.BytesReceived = g_bytesReceived;
        stats.DroppedPackets = g_dropped;
        stats.LocalPlayerId = g_localPlayerId;
        stats.BoundPort = g_localBoundPort;

        if (g_mode.load(std::memory_order_acquire) == Mode::Client)
            stats.CurrentPingMs = g_serverPingMs;

        for (const auto& peer : g_peers)
        {
            if (!peer.Connected)
                continue;

            ++stats.ConnectedPeers;
            if (g_mode.load(std::memory_order_acquire) == Mode::Host &&
                peer.PingMs &&
                (!stats.CurrentPingMs || peer.PingMs < stats.CurrentPingMs))
            {
                stats.CurrentPingMs = peer.PingMs;
            }
        }

        cached = stats; cachedAt = NowMs();
        return stats;
    }

    std::vector<PeerInfo> GetPeers()
    {
        static thread_local std::vector<PeerInfo> cached{};
        static thread_local std::uint64_t cachedAt = 0;
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (!lock.owns_lock()) return NowMs() - cachedAt <= 250 ? cached : std::vector<PeerInfo>{};

        std::vector<PeerInfo> peers;
        peers.reserve(g_peers.size());

        for (const auto& peer : g_peers)
        {
            PeerInfo info{};
            info.PlayerId = peer.PlayerId;
            info.PingMs = peer.PingMs;
            info.LastSeenMs = peer.LastSeenMs;
            info.LastTransformMs = peer.LastTransformMs;
            info.Connected = peer.Connected;
            info.HasTransform = peer.HasTransform;
            info.HasSnapshot = peer.HasSnapshot;
            info.VisualRevision = peer.VisualRevision;
            info.Position = peer.Position;
            info.CapturedUs = peer.CapturedUs; info.ArrivedUs = peer.ArrivedUs;
            info.HasRotation = peer.HasRotation;
            std::memcpy(info.Rotation, peer.Rotation, sizeof(info.Rotation));
            info.Snapshot = peer.Snapshot;

            if (peer.HasAddress)
            {
                info.Address = AddressText(peer.Address);
                info.Port = ntohs(peer.Address.sin_port);
            }
            else if (g_mode.load(std::memory_order_acquire) == Mode::Client)
            {
                info.Address = "via host";
                info.Port = g_port;
            }

            peers.push_back(std::move(info));
        }

        cached = peers; cachedAt = NowMs();
        return peers;
    }

    bool GetVisualState(std::uint32_t playerId, std::uint32_t& revision, std::vector<std::uint8_t>& bytes, std::uint32_t skipRevision)
    {
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (!lock.owns_lock()) return false;
        const auto* peer = FindPeer(playerId);
        if (!peer || !peer->Connected || !peer->VisualRevision || peer->VisualRevision == skipRevision) return false;
        revision = peer->VisualRevision; bytes = peer->VisualBytes; return true;
    }

    std::uint32_t GetLocalPlayerId()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_localPlayerId;
    }

    void PublishQuestJournal(const AmalurNet::QuestJournal& journal)
    {
        if (!AmalurNet::ValidQuestJournal(journal)) return;
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (!lock.owns_lock() || g_mode.load() != Mode::Host) return;
        const bool changed = !g_hasLocalJournal || journal.Tracked != g_localJournal.Tracked ||
            journal.Records.size() != g_localJournal.Records.size() ||
            (!journal.Records.empty() && std::memcmp(journal.Records.data(), g_localJournal.Records.data(),
                journal.Records.size() * sizeof(AmalurNet::QuestRecord)));
        const auto revision = g_localJournal.Revision + (changed ? 1u : 0u);
        g_localJournal = journal; g_localJournal.Revision = revision; g_localJournal.ReceivedAtMs = NowMs();
        g_hasLocalJournal = true;
        if (changed) { g_journalChunk = 0; g_nextJournalSend = 0; }
    }

    bool GetHostQuestJournal(AmalurNet::QuestJournal& journal)
    {
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (!lock.owns_lock() || g_mode.load() != Mode::Client || !g_hasHostJournal ||
            NowMs() - g_hostJournal.ReceivedAtMs > 3000) return false;
        journal = g_hostJournal; return true;
    }

    bool ExchangeWorldClock(std::uint32_t space, std::uint32_t& ticks)
    {
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (!lock.owns_lock() || !space || !g_hasLocalSnapshot || g_localSnapshot.SpaceKey != space) return false;
        const auto now = NowMs();
        if (g_mode.load() == Mode::Host && ticks < AmalurNet::WorldDayTicks)
        {
            g_clockSpace = space; g_clockEncoded = ticks + 1; g_clockReceived = now;
        }
        if (g_mode.load() != Mode::Client || g_clockSpace != space || !g_clockEncoded ||
            now - g_clockReceived > 1500) return false;
        ticks = g_clockEncoded - 1;
        return true;
    }

    void PublishWorldActors(const std::vector<WorldActorObservation>& actors)
    {
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (!lock.owns_lock() || g_mode.load() != Mode::Host) return;
        g_worldCapturedAt = NowMs();
        g_worldOutgoing.clear();
        std::set<std::uint32_t> names, duplicates;
        for (const auto& actor : actors)
            if (!names.insert(actor.EntityKey).second) duplicates.insert(actor.EntityKey);
        for (const auto& actor : actors)
        {
            if (g_worldOutgoing.size() == AmalurNet::MaxWorldActors) break;
            if (!actor.EntityKey || duplicates.count(actor.EntityKey) || !actor.SpaceKey ||
                actor.SpaceKey != g_localSnapshot.SpaceKey || !std::isfinite(actor.Position.X) ||
                !std::isfinite(actor.Position.Y) || !std::isfinite(actor.Position.Z) ||
                actor.Health > actor.MaxHealth || actor.MaxHealth > 0x7FFFFFFFu) continue;
            if (actor.HasRotation)
            {
                float norm = 0;
                for (float v : actor.Rotation) norm += v * v;
                if (!std::isfinite(norm) || norm < 0.5f || norm > 1.5f) continue;
            }
            Packet motionCheck{};
            motionCheck.VisualBytes = sizeof(actor.Motion);
            std::memcpy(motionCheck.VisualData, &actor.Motion, sizeof(actor.Motion));
            if (!AmalurNet::ValidWorldMotion(motionCheck)) continue;
            g_worldOutgoing.push_back(actor);
        }
        if (g_worldCursor >= g_worldOutgoing.size()) g_worldCursor = 0;
        std::set<std::uint32_t> active;
        for (const auto& actor : g_worldOutgoing) active.insert(actor.EntityKey);
        for (auto it = g_worldLastSent.begin(); it != g_worldLastSent.end();)
            if (!active.count(it->first)) it = g_worldLastSent.erase(it); else ++it;
    }

    bool ReportWorldAction(const WorldAction& action)
    {
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (!lock.owns_lock() || g_mode.load() != Mode::Client || !g_localPlayerId ||
            g_actionsOutgoing.size() >= 128) return false;
        PendingAction pending{};
        auto& packet = pending.Message;
        packet.Type = PacketType::WorldAction; packet.PlayerId = g_localPlayerId;
        packet.DefinitionHandle = action.SpaceKey; packet.MotionHash = action.EntityKey;
        packet.FlagA = static_cast<std::uint8_t>(action.Kind);
        packet.ParameterA = static_cast<std::int32_t>((std::min)(action.Amount, 0x7FFFFFFFu));
        packet.Reserved = action.Flag ? 1 : 0;
        packet.PacketSequence = g_nextActionId + 1;
        if (!AmalurNet::ValidWorldAction(packet)) return false;
        ++g_nextActionId; pending.Created = NowMs();
        g_actionsOutgoing.push_back(pending);
        return true;
    }

    void AddPlayerDamage(std::uint32_t playerId, std::uint32_t amount)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_mode.load() != Mode::Host) return;
        auto* peer = FindPeer(playerId);
        // Enemies may keep striking a body; its owner is on the death screen.
        if (peer && peer->Connected && (!peer->Snapshot.Vitals.MaxHealth || peer->Snapshot.Vitals.Health))
            peer->DamageTotal += amount;
    }

    void SetPvP(bool enabled)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_mode.load() != Mode::Host) return;
        const auto rules = enabled ? g_rules.load() | AmalurNet::RulePvP : g_rules.load() & ~std::uint32_t(AmalurNet::RulePvP);
        if (rules == g_rules.exchange(rules)) return;
        for (const auto& peer : g_peers) if (peer.Connected) SendRosterTo(peer.Address);
        Logger::WriteFormat(Logger::Level::Info, "PvP %s by the host", enabled ? "enabled" : "disabled");
    }

    bool GetPvP()
    {
        return g_mode.load() != Mode::Offline && (g_rules.load() & AmalurNet::RulePvP);
    }

    bool ReportStrike(std::uint32_t target, std::uint32_t amount)
    {
        std::uint32_t space = 0;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            space = g_localSnapshot.SpaceKey;
            if (g_mode.load() == Mode::Host) return ApplyStrike(1, target, amount, space);
        }
        return GetPvP() && ReportWorldAction({AmalurNet::WorldActionKind::Strike, space, target, amount, false});
    }

    std::uint32_t TakeStrikes(std::uint32_t& attacker)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto amount = g_strikePending; g_strikePending = 0; attacker = g_strikeBy;
        return g_mode.load() == Mode::Offline ? 0 : amount;
    }

    bool Kick(std::uint32_t playerId)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto* peer = g_mode.load() == Mode::Host ? FindPeer(playerId) : nullptr;
        if (!peer) return false;
        Packet goodbye{}; goodbye.Type = PacketType::Goodbye; goodbye.PlayerId = g_localPlayerId; goodbye.ParameterA = 1;
        const auto address = peer->Address;
        for (unsigned copy = 0; copy < 5; ++copy) SendTo(address, goodbye);
        Logger::WriteFormat(Logger::Level::Info, "Player %u removed by the host", playerId);
        RemoveHostPeer(playerId);
        return true;
    }

    bool Summon(std::uint32_t playerId)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto* peer = g_mode.load() == Mode::Host ? FindPeer(playerId) : nullptr;
        if (!peer || !peer->Connected || !peer->HasSnapshot || !peer->Snapshot.DefinitionHandle) return false;
        ++peer->Summons;
        return true;
    }

    bool TakeSummon()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const bool value = g_summoned; g_summoned = false;
        return value;
    }

    void SetLocalPlace(std::uint32_t key)
    {
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (lock.owns_lock()) g_localPlace = key;
    }

    void SetLocalDefeatedBy(std::uint32_t playerId)
    {
        std::lock_guard<std::mutex> lock(g_mutex); g_localDefeatedBy = playerId;
    }

    std::uint32_t TakePlayerDamage()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto amount = g_damagePending; g_damagePending = 0;
        return g_mode.load() == Mode::Client ? amount : 0;
    }

    void PopWorldActions(std::vector<WorldAction>& actions)
    {
        actions.clear();
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (!lock.owns_lock() || g_mode.load() != Mode::Host) return;
        actions.assign(g_actionsReady.begin(), g_actionsReady.end());
        g_actionsReady.clear();
    }

    std::vector<WorldActorObservation> GetHostWorldActors()
    {
        std::vector<WorldActorObservation> result;
        GetHostWorldActors(result);
        return result;
    }

    bool GetHostWorldActors(std::vector<WorldActorObservation>& result)
    {
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (!lock.owns_lock()) return false;
        result.clear();
        const auto now = NowMs();
        for (const auto& entry : g_hostWorldActors)
            if (entry.second.SpaceKey == g_localSnapshot.SpaceKey && now - entry.second.ReceivedAtMs <= 3000)
                result.push_back(entry.second);
        return true;
    }

    bool SendMotionEvent(const MotionEventPacket& event)
    {
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (!lock.owns_lock() || !g_localPlayerId || g_motionOutgoing.size() >= 128) return false;
        g_motionOutgoing.push_back(event);
        return true;
    }

    bool PopMotionEvent(MotionEventPacket& event)
    {
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (!lock.owns_lock()) return false;
        if (g_motionQueue.empty())
            return false;

        event = g_motionQueue.front();
        g_motionQueue.pop_front();
        return true;
    }

}
