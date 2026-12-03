#pragma once
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <cstring>

namespace AmalurNet
{
    constexpr std::uint32_t Magic = 0x504F4341; // ACOP
    constexpr std::uint16_t ProtocolVersion = 18;
    constexpr std::uint16_t DefaultPort = 7777;
    constexpr std::size_t MaxPlayers = 16;

    enum class PacketType : std::uint8_t
    {
        Hello = 1,
        Welcome = 2,
        Transform = 3,
        Ping = 4,
        Pong = 5,
        Goodbye = 6,
        MotionEvent = 7,
        PlayerLeft = 8,
        PlayerSnapshot = 9,
        PeerJoined = 10,
        DiscoveryRequest = 11,
        DiscoveryResponse = 12,
        Roster = 13,
        VisualChunk = 14,
        VisualAck = 15,
        WorldActor = 16,
        WorldRoster = 17,
        QuestJournal = 18
    };

#pragma pack(push, 1)
    struct Packet
    {
        std::uint32_t MagicValue = Magic;
        std::uint16_t Version = ProtocolVersion;
        PacketType Type = PacketType::Hello;
        std::uint8_t Reserved = 0;
        std::uint32_t PlayerId = 0;
        std::uint32_t Sequence = 0;
        std::uint64_t TimestampMs = 0;
        float X = 0.0f;
        float Y = 0.0f;
        float Z = 0.0f;
        std::uint32_t MotionHash = 0;
        std::int32_t RequestedVariant = 0;
        std::int32_t ParameterA = 0;
        std::int32_t ParameterB = 0;
        std::uint32_t SenderTick = 0;
        std::uint32_t PacketSequence = 0;
        std::uint8_t FlagA = 0;
        std::uint8_t MotionReserved[3]{};

        // Protocol v4 player-state snapshot. These are game/resource handles or
        // compact flags, never raw process pointers.
        std::uint32_t DefinitionHandle = 0;
        std::uint32_t PlayerSetupValue = 0;
        std::uint32_t SnapshotFlags = 0;
        std::uint32_t SnapshotRevision = 0;

        // Host session and per-connection challenge. Never accept packets from
        // an earlier connection even when the UDP endpoint is reused.
        std::uint64_t SessionId = 0;
        std::uint64_t ConnectionId = 0;
        std::uint32_t RosterIds[MaxPlayers]{};
        std::uint32_t VisualRevision = 0;
        std::uint32_t VisualBytes = 0;
        std::uint16_t VisualIndex = 0;
        std::uint16_t VisualCount = 0;
        std::uint8_t VisualData[960]{};
        float Rotation[4]{ 0, 0, 0, 1 };
    };
#pragma pack(pop)

    static_assert(sizeof(Packet) == 1148, "Unexpected Amalur network packet size");

    // The host's complete selected replication set, not a list of actors to
    // destroy. An NPC may simply leave the host's interest area.
    constexpr std::uint32_t WorldDayTicks = 86400000;

    inline bool ValidWorldRoster(const Packet& packet)
    {
        if (packet.SenderTick > WorldDayTicks || !packet.DefinitionHandle || packet.VisualBytes > 128 * sizeof(std::uint32_t) ||
            packet.VisualBytes % sizeof(std::uint32_t)) return false;
        for (std::size_t i = 0; i < packet.VisualBytes; i += sizeof(std::uint32_t))
        {
            std::uint32_t key = 0; std::memcpy(&key, packet.VisualData + i, sizeof(key));
            if (!key) return false;
            for (std::size_t j = 0; j < i; j += sizeof(std::uint32_t))
            {
                std::uint32_t other = 0; std::memcpy(&other, packet.VisualData + j, sizeof(other));
                if (key == other) return false;
            }
        }
        return true;
    }

    struct PlayerVitals
    {
        std::uint32_t Health = 0, MaxHealth = 0;
        char Name[96]{}; // bounded UTF-8, never script source
    };
    static_assert(sizeof(PlayerVitals) == 104);
    inline bool ValidPlayerVitals(const Packet& packet)
    {
        if (!packet.VisualBytes) return true;
        if (packet.VisualBytes != sizeof(PlayerVitals)) return false;
        PlayerVitals v{}; std::memcpy(&v, packet.VisualData, sizeof(v));
        if (v.Health > v.MaxHealth || v.MaxHealth > 0x7FFFFFFFu || !std::memchr(v.Name, 0, sizeof(v.Name))) return false;
        for (const unsigned char* c = reinterpret_cast<const unsigned char*>(v.Name); *c; ++c)
            if (*c < 32 || *c == 127) return false;
        return true;
    }

    inline bool ValidWorldMotion(const Packet& packet);

    inline bool ValidWorldActor(const Packet& packet)
    {
        if (!packet.DefinitionHandle || !packet.MotionHash || (packet.FlagA & ~1u) || (packet.Reserved & ~1u) ||
            !std::isfinite(packet.X) || !std::isfinite(packet.Y) || !std::isfinite(packet.Z)) return false;
        if (packet.Reserved & 1)
        {
            float length = 0;
            for (float v : packet.Rotation) { if (!std::isfinite(v)) return false; length += v * v; }
            if (!std::isfinite(length) || length < 0.5f || length > 1.5f) return false;
        }
        if (!ValidWorldMotion(packet)) return false;
        if (!(packet.FlagA & 1)) return packet.ParameterA == 0 && packet.ParameterB == 0;
        return packet.ParameterA >= 0 && packet.ParameterB >= 1 && packet.ParameterA <= packet.ParameterB;
    }

    // Native clip-queue requests: values and stable resource keys only.
    // MotionEvent reuses VisualData; no packet growth or IP fragmentation.
    struct AnimationRequest
    {
        std::uint32_t RigKey = 0;
        std::uint32_t ResourceKeyA = 0;
        std::uint32_t ResourceKeyB = 0;
        std::uint32_t StartOffset = 0;
        float Blend[6]{};
        std::uint8_t BlendEnabled = 0;
        std::uint8_t Reserved[3]{};
        std::int32_t Variants[4]{ -1, -1, -1, -1 };
        float Weights[4]{ 1, 0, 0, 0 };
        std::uint8_t Track = 0;
        std::uint8_t SelectedVariants = 0;
        std::uint8_t PlaybackStarted = 0; // committed onset, not a graph candidate
        std::uint8_t QueueReserved = 0;
        std::uint32_t CatalogKey = 0;
    };
    static_assert(sizeof(AnimationRequest) == 84);

    inline bool ValidAnimation(const Packet& packet)
    {
        AnimationRequest request{};
        std::memcpy(&request, packet.VisualData, sizeof(request));
        float speed = 0;
        std::memcpy(&speed, &packet.ParameterA, sizeof(speed));
        if (!packet.MotionHash || !request.RigKey || packet.FlagA > 1 ||
            packet.ParameterB < -1 || packet.ParameterB > 65535 ||
            packet.RequestedVariant < -1 || request.BlendEnabled > 1 ||
            request.Reserved[0] || request.Reserved[1] || request.Reserved[2] ||
            request.Track >= 8 || request.SelectedVariants > 1 ||
            (request.SelectedVariants && !request.CatalogKey) ||
            request.PlaybackStarted > 1 || (request.PlaybackStarted && !request.SelectedVariants) || request.QueueReserved ||
            !std::isfinite(speed) || speed < 0 || speed > 100) return false;
        for (unsigned i = 0; i < 4; ++i)
            if (request.Variants[i] < -1 || request.Variants[i] > 65535 ||
                !std::isfinite(request.Weights[i]) || request.Weights[i] < 0 || request.Weights[i] > 1) return false;
        for (const auto value : request.Blend)
            if (!std::isfinite(value)) return false;
        return true;
    }

    // WorldActor carries a complete bounded set of live animation tracks.
    // Onset identifies a host clip group; it is never resolved as a local handle.
    struct WorldMotionTrack
    {
        std::uint32_t Hash = 0, Onset = 0, Group = 0, Elapsed = 0;
        std::int32_t SpeedBits = 0;
        AnimationRequest Animation{};
    };
    static_assert(sizeof(WorldMotionTrack) == 104);
    inline void CanonicalizeWorldVariants(WorldMotionTrack& track)
    {
        // Native active-clip enumeration order is not animation identity.
        // Keep each weight paired with its variant, with unused slots last.
        auto& a = track.Animation;
        for (unsigned i = 0; i < 4; ++i)
            for (unsigned j = i + 1; j < 4; ++j)
                if (a.Variants[j] >= 0 && (a.Variants[i] < 0 || a.Variants[j] < a.Variants[i]))
                {
                    const auto variant = a.Variants[i]; a.Variants[i] = a.Variants[j]; a.Variants[j] = variant;
                    const auto weight = a.Weights[i]; a.Weights[i] = a.Weights[j]; a.Weights[j] = weight;
                }
    }
    struct WorldMotionState
    {
        std::uint32_t Count = 0;
        WorldMotionTrack Tracks[8]{};
    };
    static_assert(sizeof(WorldMotionState) == 836);
    static_assert(sizeof(WorldMotionState) <= sizeof(Packet::VisualData));

    inline bool ValidWorldMotion(const Packet& packet)
    {
        if (!packet.VisualBytes) return true;
        if (packet.VisualBytes != sizeof(WorldMotionState)) return false;
        WorldMotionState state{};
        std::memcpy(&state, packet.VisualData, sizeof(state));
        if (state.Count > 8) return false;
        unsigned mask = 0;
        for (unsigned i = 0; i < state.Count; ++i)
        {
            const auto& motion = state.Tracks[i];
            Packet check{};
            check.MotionHash = motion.Hash; check.ParameterA = motion.SpeedBits;
            check.ParameterB = -1; check.RequestedVariant = motion.Animation.Variants[0];
            std::memcpy(check.VisualData, &motion.Animation, sizeof(motion.Animation));
            if (motion.Elapsed > 0x7FFFFFFFu || !ValidAnimation(check) || !motion.Animation.SelectedVariants ||
                motion.Animation.PlaybackStarted || (mask & (1u << motion.Animation.Track))) return false;
            bool variant = false;
            for (int v : motion.Animation.Variants) variant |= v >= 0;
            if (!variant) return false;
            mask |= 1u << motion.Animation.Track;
        }
        return true;
    }

    // Serial arithmetic: zero is a valid sequence after wraparound.
    constexpr bool IsNewer(std::uint32_t value, std::uint32_t previous)
    {
        const auto distance = value - previous;
        return distance != 0 && distance < 0x80000000u;
    }
}
