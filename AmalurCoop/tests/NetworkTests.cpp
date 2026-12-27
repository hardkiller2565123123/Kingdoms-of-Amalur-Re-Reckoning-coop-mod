#include "../src/world/QuestFollow.h"
// Exercise the actual UDP implementation; only game services are replaced.
#include "../src/network/NetworkManager.cpp"
#include <random>
#include <functional>
#include <iostream>
#include <cassert>
#include <cstdio>
#include <limits>
#include <future>

namespace Config { Settings Get() { Settings s; s.AutoConnect = true; return s; } } // legacy config must not auto-join
namespace LobbyManager
{
    int count = 1, max = 4;
    int GetPlayerCount() { return count; }
    int GetMaxPlayers() { return max; }
    void SetPlayerCount(int n) { count = n; }
}
namespace Logger
{
    void Write(const std::string&) {}
    void Write(const char*) {}
    void Write(Level, const std::string&) {}
    void Write(Level, const char*) {}
    void WriteFormat(Level, const char*, ...) {}
}
namespace PositionTracker
{
    uintptr_t GetRuntimeObject() { return 0; }
    std::uint32_t GetObjectHandle() { return 0; }
    uintptr_t GetTransformComponent() { return 0; }
    std::uint32_t GetDefinitionHandle() { return 0; }
    std::uint32_t GetPlayerSetupValue() { return 0; }
    bool fixtureHasPosition = false;
    bool HasPosition() { return fixtureHasPosition; }
    Vec3 GetPosition() { return {}; }
    Vec3 GetPosition(std::int64_t& capturedUs) { capturedUs = MotionBuffer::Now(); return {}; }
}
namespace EngineRuntime
{
    bool GetActorHealth(uintptr_t, std::uint32_t& current, std::uint32_t& maximum)
    { current = maximum = 0; return false; }
    bool IsActiveObject(uintptr_t) { return false; }
    std::uint32_t GetActorSpaceKey(std::uint32_t) { return 0; }
    uintptr_t GetComponent(uintptr_t, unsigned int, bool) { return 0; }
    bool ReadBytes(uintptr_t, void*, std::size_t) { return false; }
}
namespace CharacterVisualRuntime { bool Capture(std::vector<std::uint8_t>&) { return false; } }

std::vector<std::uint8_t> MakeArchive(bool motion, unsigned children = 0)
{
    using namespace CharacterVisualArchive;
    std::vector<std::uint8_t> out;
    const auto root = Begin(out, CharacterVisualRuntime::RenderingTag, 0);
    out.push_back(0); Write32(out, 0);
    const auto reference = Begin(out, ActorReferenceTag, 0);
    out.push_back(1); Write32(out, 0x12345678);
    const auto actor = Begin(out, ActorTag, 3);
    const auto matrices = out.size();
    out.resize(out.size() + 114);
    const float one = 1;
    std::memcpy(out.data() + matrices + 12, &one, 4);
    std::memcpy(out.data() + matrices + 57, &one, 4);
    if (motion) { const auto m = Begin(out, MotionTag, 1); out.resize(out.size() + 24); End(out, m); }
    Write32(out, children);
    for (unsigned i = 0; i < children; ++i)
    {
        const auto ref = Begin(out, ActorReferenceTag, 0); out.push_back(0); End(out, ref);
    }
    End(out, actor); End(out, reference); End(out, root); return out;
}
sockaddr_in Endpoint(unsigned short port)
{
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port); return a;
}
Packet Hello(std::uint64_t nonce)
{
    Packet p{}; p.Type = PacketType::Hello; p.ConnectionId = nonce; return p;
}
Packet ClientPacket(PacketType type, const PeerState& peer, std::uint32_t sequence)
{
    Packet p{}; p.Type = type; p.PlayerId = peer.PlayerId; p.SessionId = g_sessionId;
    p.ConnectionId = peer.ConnectionId; p.Sequence = sequence; return p;
}

void QuestFollowTests()
{
    using namespace AmalurNet; using Kind = QuestStep::Kind;
    QuestJournal host, mine; QuestStep step{}; QuestFollower f;
    host.Records = {{1,1,10},{2,1,20},{3,1,30},{4,2,40}};
    mine.Records = {{1,1,10},{2,1,99},{3,1,30},{4,2,40}};      // quest 2 differs from the beginning
    assert(!f.Next(host, mine, step));
    host.Records[0].Stage = 15; host.Records[1].Stage = 25;
    assert(f.Next(host, mine, step) && step.What == Kind::Stage && step.Key == 1 && step.Stage == 15);
    mine.Records[0].Stage = 15; assert(!f.Next(host, mine, step)); // quest 2 is never touched
    host.Records[2] = {3,2,35};                                    // finished: final stage first
    assert(f.Next(host, mine, step) && step.What == Kind::Stage && step.Key == 3 && step.Stage == 35);
    mine.Records[2].Stage = 35;
    assert(f.Next(host, mine, step) && step.What == Kind::Complete && step.Key == 3);
    mine.Records[2].State = 2; assert(!f.Next(host, mine, step));
    host.Records.push_back({5,1,7});                               // new quest
    assert(f.Next(host, mine, step) && step.What == Kind::Start && step.Key == 5);
    mine.Records.push_back({5,1,0});
    assert(f.Next(host, mine, step) && step.What == Kind::Stage && step.Key == 5 && step.Stage == 7);
    mine.Records[4].Stage = 7; assert(!f.Next(host, mine, step));
    mine.Records[0].Stage = 18; assert(!f.Next(host, mine, step)); // joiner is ahead: leave it alone
    host.Records[0].Stage = 16; assert(!f.Next(host, mine, step));
    host.Records.push_back({6,1,3}); unsigned tries = 0;           // a start that never works is given up
    while (f.Next(host, mine, step)) { assert(step.Key == 6); ++tries; }
    assert(tries == 5);
    QuestFollower fresh; QuestJournal more = host; more.Records.push_back({8,1,1});
    assert(!fresh.Next(more, mine, step));                         // differences at join are not changes
    mine.Records[0].Stage = -1; QuestFollower unknown; host.Records = {{1,1,-1}}; mine.Records = {{1,1,-1}};
    assert(!unknown.Next(host, mine, step)); host.Records[0].Stage = 5; assert(!unknown.Next(host, mine, step));
}
// A body with one model (0: empty place, negative: hidden) in each place.
std::vector<std::uint8_t> Body(const std::vector<int>& places, std::uint32_t material = 0)
{
    using namespace CharacterVisualArchive;
    std::vector<std::uint8_t> out;
    const auto root = Begin(out, CharacterVisualRuntime::RenderingTag, 0);
    out.push_back(0); Write32(out, 1); Write32(out, 5); Write32(out, 6);
    const auto part = [&](auto&& self, int key, const std::vector<int>& children) -> void
    {
        const auto reference = Begin(out, ActorReferenceTag, 0);
        out.push_back(key != 0);
        if (key)
        {
            Write32(out, std::abs(key)); const auto actor = Begin(out, ActorTag, 3);
            const auto at = out.size(); out.resize(at + 114); const float one = 1;
            std::memcpy(out.data() + at + 12, &one, 4); std::memcpy(out.data() + at + 57, &one, 4);
            if (key < 0) out[at + 106] = 4;
            Write32(out, static_cast<std::uint32_t>(children.size()));
            for (const int child : children) self(self, child, {});
            End(out, actor);
        }
        End(out, reference);
    };
    part(part, 99, places);
    End(out, root);
    Write32(out, MaterialTag); for (int i = 0; i < 13; ++i) Write32(out, material);
    return out;
}
void PartMoveTests()
{
    using namespace CharacterVisualArchive;
    const auto plan = [](const std::vector<int>& a, const std::vector<int>& b, std::vector<int>& from)
    {
        Part shown, wanted; std::vector<std::uint8_t> clean;
        assert(Normalize(Body(a), CharacterVisualRuntime::RenderingTag, false, clean) && clean == Body(a));
        assert(ReadParts(Body(a), shown) && ReadParts(Body(b), wanted));
        for (std::size_t i = 0; i < b.size(); ++i) assert(wanted.Children[i].Hidden == (b[i] < 0));
        return PlanMoves(shown, wanted, from);
    };
    std::vector<int> from;
    assert(plan({1,2,3,0}, {1,2,3,0}, from) && from == (std::vector<int>{0,1,2,-1}));
    assert(plan({1,2,3,0}, {1,0,3,2}, from) && from == (std::vector<int>{0,-1,2,1}));   // back to hand
    assert(plan({1,2,3,0}, {1,3,2,0}, from) && from == (std::vector<int>{0,2,1,-1}));   // two weapons trade places
    assert(plan({1,-2,0}, {1,0,2}, from) && from == (std::vector<int>{0,-1,1}));        // shown while moving
    assert(plan({7,7,0}, {0,7,7}, from) && from == (std::vector<int>{-1,1,0}));         // a pair of equal models
    assert(!plan({1,2,0}, {1,3,0}, from) && !plan({1,2,0}, {1,2,3}, from) &&
        !plan({1,2,3}, {1,2,0}, from) && !plan({1,2}, {1,2,0}, from));                  // other clothes
    assert(SameOutfit(Body({1,2,0}), Body({1,0,2})) && !SameOutfit(Body({1,2,0}), Body({1,2,0}, 3)));
}
int main()
{
    QuestFollowTests();
    PartMoveTests();
    using namespace CharacterVisualArchive;
    std::vector<std::uint8_t> normalized;
    auto archive = MakeArchive(true, 2);
    assert(Normalize(archive, CharacterVisualRuntime::RenderingTag, true, normalized));
    assert(normalized == MakeArchive(false, 2));
    std::vector<std::uint8_t> checked;
    assert(Normalize(normalized, CharacterVisualRuntime::RenderingTag, false, checked));
    assert(!Normalize(archive, CharacterVisualRuntime::RenderingTag, false, checked));
    for (std::size_t n = 0; n < normalized.size(); ++n)
    {
        auto shortArchive = normalized; shortArchive.resize(n);
        assert(!Normalize(shortArchive, CharacterVisualRuntime::RenderingTag, false, checked));
    }
    // Camera/culling/dirty flags must not hide peers or create new appearance
    // revisions. Stable actor fields and attached-model visibility survive.
    constexpr std::size_t rootFlags = 14 + 14 + 9 + 90 + 16;
    auto hidden = archive;
    hidden[9] |= 1;
    const std::uint32_t sourceFlags = 0x000EA147u;
    std::memcpy(hidden.data() + rootFlags, &sourceFlags, 4);
    std::vector<std::uint8_t> visible;
    assert(Normalize(hidden, CharacterVisualRuntime::RenderingTag, true, visible));
    assert(visible == normalized);
    // Animation catalog, owner identity and transient actor flags are not
    // clothing changes. The transport archive still preserves those fields.
    std::vector<std::uint8_t> key, changedKey;
    assert(Normalize(normalized, CharacterVisualRuntime::RenderingTag, false, key, true));
    auto animated = normalized;
    const std::uint32_t runtimeValue = 0x12345678u;
    std::memcpy(animated.data() + rootFlags - 4, &runtimeValue, 4);
    std::memcpy(animated.data() + rootFlags + 4, &runtimeValue, 4);
    assert(Normalize(animated, CharacterVisualRuntime::RenderingTag, false, changedKey, true));
    assert(changedKey == key);
    assert(Normalize(animated, CharacterVisualRuntime::RenderingTag, false, checked));
    assert(checked != normalized);
    animated[24] ^= 1; // root model key must invalidate appearance
    assert(Normalize(animated, CharacterVisualRuntime::RenderingTag, false, changedKey, true));
    assert(changedKey != key);
    auto oldPeer = normalized;
    oldPeer[9] |= 1;
    std::memcpy(oldPeer.data() + rootFlags, &sourceFlags, 4);
    assert(Normalize(oldPeer, CharacterVisualRuntime::RenderingTag, false, visible));
    assert(visible == normalized);
    auto bad = normalized; bad[5] = 0xFF; bad[6] = 0xFF;
    assert(!Normalize(bad, CharacterVisualRuntime::RenderingTag, false, checked));
    assert(!Normalize(MakeArchive(false, 33), CharacterVisualRuntime::RenderingTag, false, checked));
    auto withMaterials = normalized;
    Write32(withMaterials, MaterialTag);
    for (unsigned i = 0; i < 13; ++i) Write32(withMaterials, i * 0x01020304u);
    assert(Normalize(withMaterials, CharacterVisualRuntime::RenderingTag, false, checked));
    assert(checked == withMaterials);
    auto brokenMaterials = withMaterials; brokenMaterials.back() = 255;
    brokenMaterials.resize(brokenMaterials.size() - 1);
    assert(!Normalize(brokenMaterials, CharacterVisualRuntime::RenderingTag, false, checked));
    brokenMaterials = withMaterials; brokenMaterials[normalized.size()] = 0;
    assert(!Normalize(brokenMaterials, CharacterVisualRuntime::RenderingTag, false, checked));
    normalized = withMaterials;
    assert(AmalurNet::IsNewer(0, UINT32_MAX));
    assert(!AmalurNet::IsNewer(UINT32_MAX, 0));
    assert(!AmalurNet::IsNewer(1, 1));

    // An enumeration-order change must not look like a new NPC clip group.
    AmalurNet::WorldMotionTrack unordered{}, ordered{};
    unordered.Animation.Variants[0] = 8; unordered.Animation.Weights[0] = 0.75f;
    unordered.Animation.Variants[2] = 2; unordered.Animation.Weights[2] = 0.25f;
    ordered = unordered;
    std::swap(ordered.Animation.Variants[0], ordered.Animation.Variants[2]);
    std::swap(ordered.Animation.Weights[0], ordered.Animation.Weights[2]);
    AmalurNet::CanonicalizeWorldVariants(unordered);
    AmalurNet::CanonicalizeWorldVariants(ordered);
    assert(std::memcmp(&unordered, &ordered, sizeof(ordered)) == 0);
    assert(ordered.Animation.Variants[0] == 2 && ordered.Animation.Weights[0] == 0.25f);
    assert(ordered.Animation.Variants[1] == 8 && ordered.Animation.Weights[1] == 0.75f);
    assert(ordered.Animation.Variants[2] == -1 && ordered.Animation.Variants[3] == -1);
    const auto canonical = ordered;
    AmalurNet::CanonicalizeWorldVariants(ordered);
    assert(std::memcmp(&canonical, &ordered, sizeof(ordered)) == 0);

    AmalurNet::QuestJournal journal;
    for (std::uint32_t i = 1; i <= 121; ++i) journal.Records.push_back({i, i == 1 ? 1u : 2u});
    journal.Tracked = 1;
    assert(AmalurNet::ValidQuestJournal(journal));
    Packet journalChunk{}; journalChunk.Type = PacketType::QuestJournal;
    journalChunk.SnapshotRevision = 9; journalChunk.DefinitionHandle = 1;
    journalChunk.VisualBytes = 121 * sizeof(AmalurNet::QuestRecord); journalChunk.VisualCount = 2;
    const auto makeJournalChunk = [&](unsigned index) {
        auto part = journalChunk; part.VisualIndex = static_cast<std::uint16_t>(index);
        const auto offset = index * sizeof(part.VisualData);
        const auto length = (std::min)(sizeof(part.VisualData), journal.Records.size() * sizeof(AmalurNet::QuestRecord) - offset);
        std::memcpy(part.VisualData, reinterpret_cast<const std::uint8_t*>(journal.Records.data()) + offset, length);
        return part;
    };
    const auto journalHead = makeJournalChunk(0), journalTail = makeJournalChunk(1);
    AmalurNet::QuestJournalTransfer journalTransfer;
    AmalurNet::QuestJournal assembled; assembled.Tracked = 0xdeadbeef;
    assert(!journalTransfer.Accept(journalTail, assembled) && assembled.Tracked == 0xdeadbeef);
    assert(!journalTransfer.Accept(journalTail, assembled)); // duplicate incomplete chunk
    auto conflicting = journalTail; conflicting.VisualData[0] ^= 1;
    assert(!journalTransfer.Accept(conflicting, assembled));
    assert(journalTransfer.Accept(journalHead, assembled));
    assert(assembled.Tracked == 1 && assembled.Records.size() == 121);
    assert(std::memcmp(assembled.Records.data(),journal.Records.data(),journal.Records.size()*sizeof(AmalurNet::QuestRecord)) == 0);
    auto oldJournal = journalHead; oldJournal.SnapshotRevision = 8;
    assert(!journalTransfer.Accept(oldJournal, assembled));
    auto malformedJournal = journalHead; malformedJournal.VisualIndex = 2;
    assert(!journalTransfer.Accept(malformedJournal, assembled));
    malformedJournal = journalHead; malformedJournal.VisualBytes = 15368;
    assert(!journalTransfer.Accept(malformedJournal, assembled));
    malformedJournal = journalHead; malformedJournal.VisualBytes = 9;
    assert(!journalTransfer.Accept(malformedJournal, assembled));
    auto invalidJournal = journal; invalidJournal.Records[1].Key = 1;
    assert(!AmalurNet::ValidQuestJournal(invalidJournal));
    invalidJournal = journal; invalidJournal.Tracked = 2; // completed cannot be tracked
    assert(!AmalurNet::ValidQuestJournal(invalidJournal));
    invalidJournal = journal; invalidJournal.Records[0].State = 3;
    assert(!AmalurNet::ValidQuestJournal(invalidJournal));
    invalidJournal = journal; invalidJournal.Records[0].Stage = -2;
    assert(!AmalurNet::ValidQuestJournal(invalidJournal));
    invalidJournal.Records[0].Stage = 9;
    assert(AmalurNet::ValidQuestJournal(invalidJournal));
    Packet emptyJournal{}; emptyJournal.Type = PacketType::QuestJournal; emptyJournal.VisualCount = 1;
    emptyJournal.SnapshotRevision = 10;
    assert(journalTransfer.Accept(emptyJournal, assembled) && assembled.Records.empty() && !assembled.Tracked);
    journalTransfer = {}; emptyJournal.SnapshotRevision = UINT32_MAX;
    assert(journalTransfer.Accept(emptyJournal, assembled));
    emptyJournal.SnapshotRevision = 0; assert(journalTransfer.Accept(emptyJournal, assembled));
    emptyJournal.SnapshotRevision = UINT32_MAX; assert(!journalTransfer.Accept(emptyJournal, assembled));

    AmalurNet::VisualTransfer transfer;
    Packet chunk{}; chunk.VisualRevision = 1; chunk.VisualBytes = 1500;
    chunk.VisualCount = 2; chunk.VisualIndex = 1; chunk.VisualData[0] = 23;
    assert(transfer.Accept(chunk) && !transfer.Complete());
    assert(transfer.Accept(chunk));
    chunk.VisualData[0] = 24; assert(!transfer.Accept(chunk));
    chunk.VisualIndex = 0; assert(transfer.Accept(chunk) && transfer.Complete());
    chunk.VisualRevision = 2; chunk.VisualBytes = 65537; assert(!transfer.Accept(chunk));
    chunk.VisualBytes = 1500; chunk.VisualCount = 3; assert(!transfer.Accept(chunk));

    NetworkManager::Initialize();
    assert(NetworkManager::GetMode() == NetworkManager::Mode::Offline);
    assert(NetworkManager::Host(0));
    const auto a = Endpoint(42001), b = Endpoint(42002), c = Endpoint(42003), d = Endpoint(42004);
    HandleHostPacket(Hello(101), a); HandleHostPacket(Hello(102), b); HandleHostPacket(Hello(103), c);
    assert(g_peers.size() == 3 && LobbyManager::count == 4);
    HandleHostPacket(Hello(104), d); assert(g_peers.size() == 3);
    auto p = ClientPacket(PacketType::Transform, g_peers[0], UINT32_MAX);
    p.X = 10; HandleHostPacket(p, a); assert(g_peers[0].Position.X == 10);
    p.Sequence = 0; p.X = 20; HandleHostPacket(p, a); assert(g_peers[0].Position.X == 20);
    p.Sequence = UINT32_MAX; p.X = 30; HandleHostPacket(p, a); assert(g_peers[0].Position.X == 20);
    p.Sequence = 1; p.X = std::numeric_limits<float>::infinity();
    HandleHostPacket(p, a); assert(g_peers[0].Position.X == 20);
    p.X = 30; ++p.ConnectionId; HandleHostPacket(p, a); assert(g_peers[0].Position.X == 20);
    --p.ConnectionId; ++p.SessionId; HandleHostPacket(p, a); assert(g_peers[0].Position.X == 20);
    --p.SessionId; p.PlayerId = 3; HandleHostPacket(p, a); assert(g_peers[0].Position.X == 20);
    // World unload must revoke the old pose, block in-flight movement, and
    // resume only after a newer loaded snapshot. Older readiness is ignored.
    auto loading = ClientPacket(PacketType::PlayerSnapshot, g_peers[0], 1);
    loading.SnapshotRevision = 1;
    HandleHostPacket(loading, a);
    assert(g_peers[0].HasSnapshot && !g_peers[0].HasTransform);
    auto lateTransform = ClientPacket(PacketType::Transform, g_peers[0], 2);
    lateTransform.X = 40; HandleHostPacket(lateTransform, a);
    assert(!g_peers[0].HasTransform);
    auto loaded = loading; loaded.SnapshotRevision = 2;
    loaded.DefinitionHandle = 12; loaded.SnapshotFlags = 3;
    HandleHostPacket(loaded, a);
    HandleHostPacket(loading, a);
    assert(g_peers[0].Snapshot.DefinitionHandle == 12);
    HandleHostPacket(lateTransform, a);
    assert(g_peers[0].HasTransform && g_peers[0].Position.X == 40);
    const std::uint32_t spaceKey = 0xF1234567u;
    auto newArea = loaded; newArea.SnapshotRevision = 3;
    std::memcpy(&newArea.ParameterA, &spaceKey, 4);
    HandleHostPacket(newArea, a);
    assert(g_peers[0].Snapshot.SpaceKey == spaceKey && !g_peers[0].HasTransform);
    HandleHostPacket(lateTransform, a); assert(!g_peers[0].HasTransform);
    lateTransform.DefinitionHandle = spaceKey;
    HandleHostPacket(lateTransform, a); assert(g_peers[0].HasTransform);
    const auto roundTrip = MakeSnapshotPacket(g_peers[0].PlayerId, g_peers[0].Snapshot);
    std::uint32_t decodedSpace = 0; std::memcpy(&decodedSpace, &roundTrip.ParameterA, 4);
    assert(decodedSpace == spaceKey);
    // Vitals use the snapshot revision: malformed/newer and stale packets
    // must not overwrite the accepted character name or health.
    auto vitalsPacket = newArea; vitalsPacket.SnapshotRevision = 4;
    AmalurNet::PlayerVitals vitals{};
    vitals.Health = 30; vitals.MaxHealth = 100;
    std::strcpy(vitals.Name, "Character | literal");
    vitalsPacket.VisualBytes = sizeof(vitals);
    std::memcpy(vitalsPacket.VisualData, &vitals, sizeof(vitals));
    assert(AmalurNet::ValidPlayerVitals(vitalsPacket));
    HandleHostPacket(vitalsPacket, a);
    assert(g_peers[0].Snapshot.Vitals.Health == 30);
    const auto vitalsRoundTrip = MakeSnapshotPacket(g_peers[0].PlayerId, g_peers[0].Snapshot);
    assert(vitalsRoundTrip.VisualBytes == sizeof(vitals));
    assert(std::memcmp(vitalsRoundTrip.VisualData, &vitals, sizeof(vitals)) == 0);
    HandleHostPacket(newArea, a);
    assert(g_peers[0].Snapshot.Vitals.Health == 30);
    auto invalidVitals = vitalsPacket; invalidVitals.SnapshotRevision = 5;
    --invalidVitals.VisualBytes;
    assert(!AmalurNet::ValidPlayerVitals(invalidVitals));
    HandleHostPacket(invalidVitals, a);
    assert(g_peers[0].Snapshot.Revision == 4);
    invalidVitals.VisualBytes = sizeof(vitals);
    for (int invalidCase = 0; invalidCase < 4; ++invalidCase)
    {
        auto badVitals = vitals;
        if (invalidCase == 0) badVitals.Health = 101;
        if (invalidCase == 1) badVitals.MaxHealth = UINT32_MAX;
        if (invalidCase == 2) std::memset(badVitals.Name, 'a', sizeof(badVitals.Name));
        if (invalidCase == 3) badVitals.Name[0] = '\n';
        std::memcpy(invalidVitals.VisualData, &badVitals, sizeof(badVitals));
        assert(!AmalurNet::ValidPlayerVitals(invalidVitals));
        HandleHostPacket(invalidVitals, a);
        assert(g_peers[0].Snapshot.Revision == 4);
    }
    vitals.Health = 0;
    std::memcpy(vitalsPacket.VisualData, &vitals, sizeof(vitals));
    assert(AmalurNet::ValidPlayerVitals(vitalsPacket));
    vitals.MaxHealth = 0;
    std::memcpy(vitalsPacket.VisualData, &vitals, sizeof(vitals));
    assert(AmalurNet::ValidPlayerVitals(vitalsPacket));
    auto motion = ClientPacket(PacketType::MotionEvent, g_peers[0], 1);
    motion.DefinitionHandle = spaceKey;
    motion.MotionHash = 123; motion.RequestedVariant = -1; motion.PacketSequence = 77;
    const float animationSpeed = 1.25f;
    std::memcpy(&motion.ParameterA, &animationSpeed, 4);
    AmalurNet::AnimationRequest animation{};
    animation.RigKey = 0x123456; animation.ResourceKeyA = 0xABC;
    animation.StartOffset = 150; animation.BlendEnabled = 1; animation.Blend[2] = 0.5f;
    std::memcpy(motion.VisualData, &animation, sizeof(animation));
    assert(AmalurNet::ValidAnimation(motion));
    auto wrongAreaMotion = motion; wrongAreaMotion.DefinitionHandle = spaceKey + 1;
    HandleHostPacket(wrongAreaMotion, a); assert(g_motionQueue.empty());
    auto statePacket = motion;
    statePacket.ParameterB = 37; assert(AmalurNet::ValidAnimation(statePacket));
    statePacket.ParameterB = -1; assert(AmalurNet::ValidAnimation(statePacket));
    statePacket.ParameterB = -2; assert(!AmalurNet::ValidAnimation(statePacket));
    statePacket.ParameterB = 65536; assert(!AmalurNet::ValidAnimation(statePacket));
    auto trackAnimation = animation;
    trackAnimation.SelectedVariants = 1; trackAnimation.Track = 7;
    trackAnimation.CatalogKey = 0x321; trackAnimation.Variants[0] = 2;
    auto trackPacket = motion;
    std::memcpy(trackPacket.VisualData, &trackAnimation, sizeof(trackAnimation));
    assert(AmalurNet::ValidAnimation(trackPacket));
    trackAnimation.PlaybackStarted = 1;
    std::memcpy(trackPacket.VisualData, &trackAnimation, sizeof(trackAnimation));
    assert(AmalurNet::ValidAnimation(trackPacket));
    trackAnimation.PlaybackStarted = 2;
    std::memcpy(trackPacket.VisualData, &trackAnimation, sizeof(trackAnimation));
    assert(!AmalurNet::ValidAnimation(trackPacket));
    trackAnimation.PlaybackStarted = 1; trackAnimation.SelectedVariants = 0;
    std::memcpy(trackPacket.VisualData, &trackAnimation, sizeof(trackAnimation));
    assert(!AmalurNet::ValidAnimation(trackPacket));
    trackAnimation.PlaybackStarted = 0; trackAnimation.SelectedVariants = 1;
    // "Layer ended" is an event for overlay tracks only.
    const auto validStop = [&](std::uint8_t stopped, std::uint8_t started, std::uint8_t track) {
        auto stop = trackAnimation; stop.Stopped = stopped; stop.PlaybackStarted = started; stop.Track = track;
        auto packet = motion; std::memcpy(packet.VisualData, &stop, sizeof(stop));
        return AmalurNet::ValidAnimation(packet);
    };
    assert(validStop(1, 0, 7) && !validStop(1, 0, 0) && !validStop(1, 1, 7) && !validStop(2, 0, 7));
    trackAnimation.Track = 8;
    std::memcpy(trackPacket.VisualData, &trackAnimation, sizeof(trackAnimation));
    assert(!AmalurNet::ValidAnimation(trackPacket));
    trackAnimation.Track = 0; trackAnimation.CatalogKey = 0;
    std::memcpy(trackPacket.VisualData, &trackAnimation, sizeof(trackAnimation));
    assert(!AmalurNet::ValidAnimation(trackPacket));
    trackAnimation.CatalogKey = 0x321; trackAnimation.Weights[0] = std::numeric_limits<float>::quiet_NaN();
    std::memcpy(trackPacket.VisualData, &trackAnimation, sizeof(trackAnimation));
    assert(!AmalurNet::ValidAnimation(trackPacket));
    NetworkManager::MotionEventPacket outbound{};
    outbound.MotionHash = motion.MotionHash; outbound.ParameterA = motion.ParameterA;
    outbound.Animation = animation; outbound.PacketSequence = 90;
    const auto sequenceBeforeEnqueue = g_sequence;
    assert(NetworkManager::SendMotionEvent(outbound));
    assert(g_sequence == sequenceBeforeEnqueue); // render-side enqueue performs no UDP send
    assert(g_motionOutgoing.size() == 1 && g_motionOutgoing.front().PacketSequence == 90);

    auto malformedMotion = motion;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    std::memcpy(&malformedMotion.ParameterA, &nan, 4);
    HandleHostPacket(malformedMotion, a); assert(g_motionQueue.empty());
    auto invalidAnimation = animation; invalidAnimation.BlendEnabled = 2;
    std::memcpy(malformedMotion.VisualData, &invalidAnimation, sizeof(invalidAnimation));
    malformedMotion.ParameterA = motion.ParameterA;
    HandleHostPacket(malformedMotion, a); assert(g_motionQueue.empty());
    HandleHostPacket(motion, a); HandleHostPacket(motion, a);
    assert(g_motionQueue.size() == 1);
    assert(g_motionQueue.front().PacketSequence == 77);
    assert(g_motionQueue.front().Animation.RigKey == animation.RigKey);
    assert(g_motionQueue.front().Animation.ResourceKeyA == animation.ResourceKeyA);
    assert(g_motionQueue.front().Animation.StartOffset == 150);
    assert(g_motionQueue.front().Animation.Blend[2] == 0.5f);
    ++motion.Sequence; HandleHostPacket(motion, a);
    assert(g_motionQueue.size() == 2 && g_motionQueue.back().PacketSequence == 77);
    // UDP reordering between tracks must not suppress an independent onset.
    auto upper = motion; upper.Sequence = 100;
    auto upperAnimation = animation; upperAnimation.Track = 1;
    std::memcpy(upper.VisualData, &upperAnimation, sizeof(upperAnimation));
    HandleHostPacket(upper, a);
    auto lower = motion; lower.Sequence = 99;
    HandleHostPacket(lower, a);
    assert(g_motionQueue.size() == 4 && g_motionQueue.back().Animation.Track == 0);
    HandleHostPacket(lower, a); assert(g_motionQueue.size() == 4);
    // A heartbeat has a fresh transport sequence but must not restart the clip.
    auto visual = ClientPacket(PacketType::VisualChunk, g_peers[0], 2);
    visual.VisualRevision = 1; visual.VisualBytes = static_cast<std::uint32_t>(normalized.size());
    visual.VisualCount = 1; std::memcpy(visual.VisualData, normalized.data(), normalized.size());
    HandleHostPacket(visual, a);
    assert(g_peers[0].VisualRevision == 1 && g_peers[0].VisualBytes == normalized);
    RemoveHostPeer(2); assert(g_motionQueue.empty());

    g_hasLocalSnapshot = true; g_localSnapshot.SpaceKey = spaceKey;
    std::vector<NetworkManager::WorldActorObservation> observations{
        {spaceKey, 10, {1, 2, 3}}, {spaceKey, 10, {4, 5, 6}},
        {spaceKey, 20, {7, 8, 9}}, {spaceKey + 1, 30, {1, 2, 3}}};
    NetworkManager::PublishWorldActors(observations);
    assert(g_worldOutgoing.size() == 1 && g_worldOutgoing[0].EntityKey == 20);
    observations.clear();
    for (unsigned i = 1; i <= 300; ++i) observations.push_back({spaceKey, i, {1, 2, 3}});
    NetworkManager::PublishWorldActors(observations); assert(g_worldOutgoing.size() == 240);
    g_worldCapturedAt = NowMs() - 1501;
    NetworkManager::Update();
    assert(g_worldOutgoing.empty() && g_worldLastSent.empty());
    NetworkManager::PublishWorldActors(observations);
    assert(g_worldOutgoing.size() == 240);
    g_motionRetries.push_back({outbound, 0, 2});
    const auto previousJoin = NetworkManager::GetJoinGeneration();
    assert(NetworkManager::Join("127.0.0.1", 42001));
    assert(NetworkManager::GetJoinGeneration() == previousJoin + 1);
    assert(g_motionOutgoing.empty() && g_motionRetries.empty() && g_worldOutgoing.empty()); // no queued state leaks across sessions
    Packet welcome{}; welcome.Type = PacketType::Welcome; welcome.PlayerId = 2;
    welcome.SessionId = 55; welcome.ConnectionId = g_connectionId;
    HandleClientPacket(welcome, b); assert(g_localPlayerId == 0);
    HandleClientPacket(welcome, a); assert(g_localPlayerId == 2);
    // Only authenticated host observations in the loaded local area qualify.
    g_hasLocalSnapshot = true; g_localSnapshot.SpaceKey = spaceKey;
    Packet world{}; world.Type = PacketType::WorldActor; world.PlayerId = 1;
    world.SessionId = 55; world.ConnectionId = g_connectionId;
    world.DefinitionHandle = spaceKey; world.MotionHash = 0x123; world.Sequence = 10; world.X = 42;
    HandleClientPacket(world, b); assert(g_hostWorldActors.empty());
    HandleClientPacket(world, a); assert(g_hostWorldActors.size() == 1);
    world.Sequence = 9; world.X = 99; HandleClientPacket(world, a);
    assert(g_hostWorldActors.begin()->second.Position.X == 42);
    world.Sequence = 11; world.DefinitionHandle = spaceKey + 1; HandleClientPacket(world, a);
    assert(g_hostWorldActors.begin()->second.Position.X == 42);
    world.DefinitionHandle = spaceKey; world.PlayerId = 3; HandleClientPacket(world, a);
    assert(g_hostWorldActors.begin()->second.Position.X == 42);
    world.PlayerId = 1; world.X = std::numeric_limits<float>::quiet_NaN(); HandleClientPacket(world, a);
    assert(g_hostWorldActors.begin()->second.Position.X == 42);
    world.X = 42; world.Sequence = 12; world.FlagA = 1; world.ParameterA = 73; world.ParameterB = 100;
    HandleClientPacket(world, a);
    assert(g_hostWorldActors.begin()->second.Health == 73 && g_hostWorldActors.begin()->second.MaxHealth == 100);
    auto invalidHealth = world; invalidHealth.Sequence = 13; invalidHealth.ParameterA = 101;
    HandleClientPacket(invalidHealth, a); assert(g_hostWorldActors.begin()->second.Health == 73);
    invalidHealth.ParameterA = -1; assert(!AmalurNet::ValidWorldActor(invalidHealth));
    invalidHealth.ParameterA = 0; invalidHealth.ParameterB = 0; assert(!AmalurNet::ValidWorldActor(invalidHealth));
    invalidHealth.FlagA = 2; assert(!AmalurNet::ValidWorldActor(invalidHealth));
    auto prop = world; prop.Sequence = 13; prop.SnapshotFlags = 1; prop.PlayerSetupValue = 123;
    prop.FlagA = 0; prop.ParameterA = prop.ParameterB = 0;
    HandleClientPacket(prop, a);
    const auto& receivedProp = g_hostWorldActors.at(prop.MotionHash);
    assert(receivedProp.NamedRuntimeActor && receivedProp.RuntimeRigKey == 123 && receivedProp.MaxHealth == 0);
    prop.PlayerSetupValue = 0; assert(!AmalurNet::ValidWorldActor(prop));
    // A type key marks one spawned instance; it needs the runtime flag and vitals.
    auto instance = world; instance.SnapshotFlags = 3; instance.PlayerSetupValue = 123; instance.SnapshotRevision = 777;
    assert(AmalurNet::ValidWorldActor(instance));
    instance.SnapshotRevision = 0; assert(!AmalurNet::ValidWorldActor(instance));
    instance.SnapshotRevision = 777; instance.SnapshotFlags = 4; assert(!AmalurNet::ValidWorldActor(instance));
    instance.SnapshotFlags = 0; instance.PlayerSetupValue = 0; assert(!AmalurNet::ValidWorldActor(instance));
    instance.SnapshotFlags = 1; instance.PlayerSetupValue = 123;
    instance.FlagA = 0; instance.ParameterA = instance.ParameterB = 0; assert(!AmalurNet::ValidWorldActor(instance));
    auto gateway = world; gateway.Sequence = 14; gateway.MotionReserved[0] = 2;
    HandleClientPacket(gateway, a); assert(g_hostWorldActors.at(gateway.MotionHash).Gateway == AmalurNet::GatewayState::Open);
    gateway.MotionReserved[0] = 3; assert(!AmalurNet::ValidWorldActor(gateway));
    gateway.MotionReserved[0] = 2; gateway.SnapshotFlags = 1; gateway.PlayerSetupValue = 123;
    assert(!AmalurNet::ValidWorldActor(gateway));
    world.Sequence = 15; world.ParameterA = 0; HandleClientPacket(world, a);
    assert(g_hostWorldActors.begin()->second.Health == 0 && g_hostWorldActors.begin()->second.MaxHealth == 100);
    world.Sequence = 16; world.Reserved = 1;
    world.Rotation[0] = 0; world.Rotation[1] = 0; world.Rotation[2] = 0; world.Rotation[3] = 1;
    HandleClientPacket(world, a); assert(g_hostWorldActors.begin()->second.HasRotation);
    world.Rotation[3] = 0; assert(!AmalurNet::ValidWorldActor(world));
    world.Rotation[3] = std::numeric_limits<float>::infinity(); assert(!AmalurNet::ValidWorldActor(world));
    world.Rotation[3] = 1; world.Reserved = 2; assert(!AmalurNet::ValidWorldActor(world));
    assert(NetworkManager::GetHostWorldActors().size() == 1);
    world.Reserved = 1; world.Sequence = 17;
    AmalurNet::WorldMotionState worldMotion{};
    worldMotion.Count = 1;
    auto& npcTrack = worldMotion.Tracks[0];
    npcTrack.Hash = 0x123456; npcTrack.Onset = 42; npcTrack.Group = 7;
    const float npcSpeed = 1.25f;
    std::memcpy(&npcTrack.SpeedBits, &npcSpeed, sizeof(npcSpeed));
    npcTrack.Animation.RigKey = 100; npcTrack.Animation.CatalogKey = 200;
    npcTrack.Animation.SelectedVariants = 1; npcTrack.Animation.Variants[0] = 2;
    world.VisualBytes = sizeof(worldMotion);
    std::memcpy(world.VisualData, &worldMotion, sizeof(worldMotion));
    assert(AmalurNet::ValidWorldActor(world));
    HandleClientPacket(world, a);
    assert(g_hostWorldActors.begin()->second.Motion.Tracks[0].Hash == npcTrack.Hash);
    auto badMotion = world;
    badMotion.VisualBytes -= 1; assert(!AmalurNet::ValidWorldActor(badMotion));
    worldMotion.Count = 9;
    std::memcpy(badMotion.VisualData, &worldMotion, sizeof(worldMotion));
    badMotion.VisualBytes = sizeof(worldMotion); assert(!AmalurNet::ValidWorldActor(badMotion));
    worldMotion.Count = 2; worldMotion.Tracks[1] = npcTrack; // duplicate track
    std::memcpy(badMotion.VisualData, &worldMotion, sizeof(worldMotion));
    assert(!AmalurNet::ValidWorldActor(badMotion));
    worldMotion.Count = 1; worldMotion.Tracks[0].Animation.Weights[0] = std::numeric_limits<float>::quiet_NaN();
    std::memcpy(badMotion.VisualData, &worldMotion, sizeof(worldMotion));
    assert(!AmalurNet::ValidWorldActor(badMotion));
    auto factions = badMotion; factions.VisualBytes = 0; factions.RosterIds[15] = 0;
    if (AmalurNet::ValidWorldActor(factions))
    {
        factions.RosterIds[0] = 5; factions.RosterIds[1] = 6; factions.RosterIds[15] = 3;
        assert(AmalurNet::ValidWorldActor(factions));
        factions.RosterIds[1] = 0; assert(!AmalurNet::ValidWorldActor(factions));
        factions.RosterIds[1] = 6; factions.RosterIds[15] = 16; assert(!AmalurNet::ValidWorldActor(factions));
    }
    else assert(false);
    std::vector<NetworkManager::WorldActorObservation> heldWorld = NetworkManager::GetHostWorldActors();
    std::promise<void> worldLocked, releaseWorldLock;
    auto releaseWorldFuture = releaseWorldLock.get_future();
    std::thread lockHolder([&] {
        std::lock_guard<std::mutex> held(g_mutex);
        worldLocked.set_value(); releaseWorldFuture.wait();
    });
    worldLocked.get_future().wait();
    const bool acquiredWorld = NetworkManager::GetHostWorldActors(heldWorld);
    releaseWorldLock.set_value(); lockHolder.join();
    assert(!acquiredWorld);
    assert(heldWorld.size() == 1); // contention must not impersonate an empty world
    Packet worldRoster{}; worldRoster.Type = PacketType::WorldRoster; worldRoster.PlayerId = 1;
    worldRoster.SessionId = 55; worldRoster.ConnectionId = g_connectionId;
    worldRoster.DefinitionHandle = spaceKey; worldRoster.Sequence = 20;
    assert(AmalurNet::ValidWorldRoster(worldRoster)); // empty is an authoritative release
    HandleClientPacket(worldRoster, b); assert(g_hostWorldActors.size() == 1);
    auto forgedWorldRoster = worldRoster; ++forgedWorldRoster.ConnectionId;
    HandleClientPacket(forgedWorldRoster, a); assert(g_hostWorldActors.size() == 1);
    forgedWorldRoster = worldRoster; forgedWorldRoster.PlayerId = 3;
    HandleClientPacket(forgedWorldRoster, a); assert(g_hostWorldActors.size() == 1);
    worldRoster.SenderTick = 1; // encoded midnight, distinct from an older host omitting its clock
    HandleClientPacket(worldRoster, a); assert(g_hostWorldActors.empty());
    std::uint32_t clockTicks = 999;
    assert(NetworkManager::ExchangeWorldClock(spaceKey, clockTicks) && clockTicks == 0);
    assert(!NetworkManager::ExchangeWorldClock(spaceKey + 1, clockTicks));
    auto invalidClock = worldRoster; invalidClock.SenderTick = AmalurNet::WorldDayTicks + 1;
    assert(!AmalurNet::ValidWorldRoster(invalidClock));
    HandleClientPacket(world, a); assert(g_hostWorldActors.empty()); // delayed removed actor
    world.Sequence = 22; HandleClientPacket(world, a); assert(g_hostWorldActors.size() == 1);
    worldRoster.Sequence = 21; HandleClientPacket(worldRoster, a);
    assert(g_hostWorldActors.size() == 1); // reordered roster cannot erase a newer actor
    worldRoster.Sequence = 23; worldRoster.VisualBytes = 4;
    std::memcpy(worldRoster.VisualData, &world.MotionHash, 4);
    HandleClientPacket(worldRoster, a); assert(g_worldRosterKeys.count(world.MotionHash));
    auto malformedRoster = worldRoster; malformedRoster.Sequence = 24;
    malformedRoster.VisualBytes = 3; assert(!AmalurNet::ValidWorldRoster(malformedRoster));
    HandleClientPacket(malformedRoster, a); assert(g_worldRosterSequence == 23);
    malformedRoster.VisualBytes = 964; assert(!AmalurNet::ValidWorldRoster(malformedRoster));
    malformedRoster.VisualBytes = 8;
    std::memcpy(malformedRoster.VisualData + 4, &world.MotionHash, 4);
    assert(!AmalurNet::ValidWorldRoster(malformedRoster)); // duplicate stable key
    malformedRoster.VisualBytes = 4; std::memset(malformedRoster.VisualData, 0, 4);
    assert(!AmalurNet::ValidWorldRoster(malformedRoster));
    // Max-size roster and serial wrap, including an older pre-wrap replay.
    for (std::uint32_t i = 0; i < 240; ++i)
    { const auto key = i + 1; std::memcpy(malformedRoster.VisualData + i * 4, &key, 4); }
    malformedRoster.VisualBytes = 960; assert(AmalurNet::ValidWorldRoster(malformedRoster));
    g_worldRosterSequence = UINT32_MAX; worldRoster.Sequence = 0;
    HandleClientPacket(worldRoster, a); assert(g_worldRosterSequence == 0);
    worldRoster.Sequence = UINT32_MAX; worldRoster.VisualBytes = 0;
    HandleClientPacket(worldRoster, a); assert(g_worldRosterSequence == 0 && g_hostWorldActors.size() == 1);
    ResetWorldRoster(); assert(!g_hasWorldRoster && g_worldRosterKeys.empty());
    g_localSnapshot.DefinitionHandle = 12;
    auto hostJournalPart = journalHead; hostJournalPart.PlayerId = 1;
    hostJournalPart.ConnectionId = g_connectionId; hostJournalPart.SessionId = 55;
    HandleClientPacket(hostJournalPart,b); assert(!g_hasHostJournal);
    auto badJournalSender = hostJournalPart; badJournalSender.PlayerId = 3;
    HandleClientPacket(badJournalSender,a); assert(!g_hasHostJournal);
    badJournalSender = hostJournalPart; ++badJournalSender.ConnectionId;
    HandleClientPacket(badJournalSender,a); assert(!g_hasHostJournal);
    HandleClientPacket(hostJournalPart,a); assert(!g_hasHostJournal);
    hostJournalPart = journalTail; hostJournalPart.PlayerId = 1;
    hostJournalPart.ConnectionId = g_connectionId; hostJournalPart.SessionId = 55;
    HandleClientPacket(hostJournalPart,a); assert(g_hasHostJournal && g_hostJournal.Records.size() == 121);
    ResetWorldRoster(); assert(!g_hasHostJournal && !g_hasLocalJournal);
    g_localSnapshot.SpaceKey = spaceKey + 1;
    assert(NetworkManager::GetHostWorldActors().empty());
    g_localSnapshot.SpaceKey = 0;
    auto forged = welcome; forged.PlayerId = 3;
    HandleClientPacket(forged, a); assert(g_localPlayerId == 2);
    Packet roster{}; roster.Type = PacketType::Roster; roster.PlayerId = 1;
    roster.SessionId = 55; roster.ConnectionId = g_connectionId; roster.Sequence = 10;
    roster.RosterIds[0] = 1; roster.RosterIds[1] = 2; roster.RosterIds[2] = 3;
    HandleClientPacket(roster, a); assert(FindPeer(3));
    roster.Sequence = 11; roster.RosterIds[2] = 0;
    HandleClientPacket(roster, a); assert(!FindPeer(3));
    roster.Sequence = 10; roster.RosterIds[2] = 3;
    HandleClientPacket(roster, a); assert(!FindPeer(3));
    p.Type = PacketType::Transform; p.PlayerId = 3; p.SessionId = 55; p.ConnectionId = g_connectionId;
    HandleClientPacket(p, a); assert(!FindPeer(3));

    // Player damage is a running total on the host's own position packets.
    {
        auto hit = p; hit.PlayerId = 1; hit.Sequence = FindPeer(1)->LastSequence + 1;
        hit.DefinitionHandle = FindPeer(1)->Snapshot.SpaceKey;
        const auto send = [&](std::uint32_t total) { hit.PlayerSetupValue = total; HandleClientPacket(hit, a); ++hit.Sequence; };
        send(0); assert(NetworkManager::TakePlayerDamage() == 0);
        send(7); send(7); assert(NetworkManager::TakePlayerDamage() == 7);
        send(7); assert(NetworkManager::TakePlayerDamage() == 0);  // repeated, not new
        send(0); send(12); assert(NetworkManager::TakePlayerDamage() == 5); // packet without a total
        ResetWorldRoster(); send(12); assert(NetworkManager::TakePlayerDamage() == 0); // area change
        --hit.Sequence; --hit.Sequence; send(90); assert(NetworkManager::TakePlayerDamage() == 0); // stale
        NetworkManager::AddPlayerDamage(1, 9); assert(FindPeer(1)->DamageTotal == 0); // host only
    }

    // Real loopback UDP: host receives a hello and emits a matching welcome.
    NetworkManager::Disconnect(); assert(NetworkManager::Host(0));
    sockaddr_in bound{}; int size = sizeof(bound);
    getsockname(g_socket, reinterpret_cast<sockaddr*>(&bound), &size);
    bound.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const SOCKET client = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    DWORD timeout = 1000; setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
        reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    auto hello = Hello(456);
    assert(sendto(client, reinterpret_cast<const char*>(&hello), sizeof(hello), 0,
        reinterpret_cast<const sockaddr*>(&bound), sizeof(bound)) == sizeof(hello));
    NetworkManager::Update();
    Packet reply{};
    std::uint8_t welcomeWire[sizeof(Packet)]; const int welcomeSize = recv(client, reinterpret_cast<char*>(welcomeWire), sizeof(welcomeWire), 0);
    assert(welcomeSize > 0 && welcomeSize < 200 && AmalurNet::UnpackFromWire(welcomeWire, static_cast<std::size_t>(welcomeSize), reply));
    assert(reply.Type == PacketType::Welcome && reply.PlayerId == 2 && reply.ConnectionId == 456 && reply.SessionId);
    {
        auto& peer = *FindPeer(2); const auto vitals = peer.Snapshot.Vitals;
        peer.Snapshot.Vitals.Health = 10; peer.Snapshot.Vitals.MaxHealth = 56;
        NetworkManager::AddPlayerDamage(2, 4); NetworkManager::AddPlayerDamage(2, 3); assert(peer.DamageTotal == 7);
        peer.Snapshot.Vitals.Health = 0; NetworkManager::AddPlayerDamage(2, 5); assert(peer.DamageTotal == 7);
        peer.Snapshot.Vitals = vitals; assert(NetworkManager::TakePlayerDamage() == 0);
    }
    // World actions: refused silently until they make sense, then applied once.
    {
        auto& actor = *FindPeer(2);
        const auto sender = actor.Address;
        auto action = ClientPacket(PacketType::WorldAction, actor, 50);
        action.DefinitionHandle = 456; action.MotionHash = 99; action.PacketSequence = 1;
        action.FlagA = 1; action.ParameterA = 25;
        std::vector<NetworkManager::WorldAction> ready;
        g_localSnapshot.SpaceKey = 456;
        HandleHostPacket(action, sender); NetworkManager::PopWorldActions(ready); assert(ready.empty()); // no snapshot yet
        actor.HasSnapshot = true; actor.Snapshot.SpaceKey = 456; actor.Snapshot.DefinitionHandle = 1;
        auto stranger = sender; stranger.sin_port ^= 1;
        HandleHostPacket(action, stranger); NetworkManager::PopWorldActions(ready); assert(ready.empty());
        action.Sequence = 51; HandleHostPacket(action, sender);
        action.Sequence = 52; HandleHostPacket(action, sender); // resend
        NetworkManager::PopWorldActions(ready);
        assert(ready.size() == 1 && ready[0].EntityKey == 99 && ready[0].Amount == 25 && !ready[0].Flag && ready[0].PlayerId == 2);
        action.Sequence = 53; HandleHostPacket(action, sender); NetworkManager::PopWorldActions(ready); assert(ready.empty());
        const auto refused = [&](auto change) {
            auto bad = action; ++action.Sequence; bad.Sequence = action.Sequence; bad.PacketSequence = 100 + action.Sequence;
            change(bad); HandleHostPacket(bad, sender); NetworkManager::PopWorldActions(ready); return ready.empty();
        };
        assert(refused([](Packet& v) { v.DefinitionHandle = 457; }));
        assert(refused([](Packet& v) { v.ParameterA = 0; }));
        assert(refused([](Packet& v) { v.ParameterA = -5; }));
        assert(refused([](Packet& v) { v.FlagA = 3; }));
        assert(refused([](Packet& v) { v.PacketSequence = 0; }));
        assert(refused([](Packet& v) { v.Reserved = 2; }));
        assert(!refused([](Packet&) {}));
        g_localSnapshot.SpaceKey = 0;
    }
    closesocket(client);

    // Wire form: every packet survives the trip, damaged data never passes as one.
    {
        std::mt19937 random(5); std::size_t smallest = sizeof(Packet);
        for (unsigned round = 0; round < 20000; ++round)
        {
            Packet in{}; auto* bytes = reinterpret_cast<std::uint8_t*>(&in);
            const unsigned filled = random() % 101;
            for (std::size_t i = 8; i < sizeof(in); ++i) if (round && random() % 100 < filled) bytes[i] = static_cast<std::uint8_t>(random());
            std::uint8_t wire[sizeof(Packet)]; const auto size = AmalurNet::PackForWire(in, wire);
            Packet out{}; std::memset(&out, 0xCC, sizeof(out));
            assert(size <= sizeof(Packet) && AmalurNet::UnpackFromWire(wire, size, out) && !std::memcmp(&in, &out, sizeof(in)));
            smallest = (std::min)(smallest, size);
            if (size < sizeof(Packet))
            {
                assert(!AmalurNet::UnpackFromWire(wire, size - 1, out)); // cut short
                for (auto& byte : wire) if (random() % 8 == 0) byte = static_cast<std::uint8_t>(random());
                struct { Packet value; std::uint8_t guard[64]; } safe; std::memset(&safe, 0x5A, sizeof(safe));
                AmalurNet::UnpackFromWire(wire, 8 + random() % (sizeof(wire) - 8), safe.value);
                for (const auto byte : safe.guard) assert(byte == 0x5A); // never writes past the packet
            }
        }
        std::cout << "PASS: wire packing, 20000 packets, empty packet " << smallest << " bytes" << std::endl;
    }

    // Finding a host. A plain socket plays the host on every local address.
    {
        NetworkManager::Disconnect();
        const SOCKET fake = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in any{}; any.sin_family = AF_INET; any.sin_addr.s_addr = htonl(INADDR_ANY);
        assert(bind(fake, reinterpret_cast<sockaddr*>(&any), sizeof(any)) == 0);
        int size = sizeof(any); getsockname(fake, reinterpret_cast<sockaddr*>(&any), &size);
        const auto port = ntohs(any.sin_port);
        u_long nonBlocking = 1; ioctlsocket(fake, FIONBIO, &nonBlocking);
        std::set<std::uint32_t> searched; unsigned hellos = 0; sockaddr_in asked{};
        const auto pump = [&](unsigned ms, const std::function<void(const Packet&, const sockaddr_in&)>& handle)
        {
            const auto end = GetTickCount64() + ms;
            while (GetTickCount64() < end)
            {
                NetworkManager::Update();
                Packet in{}; sockaddr_in from{}; int length = sizeof(from);
                std::uint8_t wire[sizeof(Packet)]; int got = 0;
                while ((got = recvfrom(fake, reinterpret_cast<char*>(wire), sizeof(wire), 0, reinterpret_cast<sockaddr*>(&from), &length)) > 0)
                {
                    assert(AmalurNet::UnpackFromWire(wire, static_cast<std::size_t>(got), in));
                    if (in.Type == PacketType::DiscoveryRequest) { searched.insert(from.sin_addr.s_addr); asked = from; }
                    if (in.Type == PacketType::Hello) ++hellos;
                    handle(in, from); length = sizeof(from);
                }
                Sleep(5);
            }
        };
        const auto answer = [&](const sockaddr_in& to, int players, std::uint16_t version)
        {
            Packet out{}; out.MagicValue = AmalurNet::Magic; out.Version = version; out.Type = PacketType::DiscoveryResponse;
            out.ParameterA = players; out.ParameterB = 4; out.SenderTick = port;
            sendto(fake, reinterpret_cast<const char*>(&out), sizeof(out), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
        };
        assert(NetworkManager::Join("auto", port));
        pump(300, [](const Packet&, const sockaddr_in&) {});
        std::set<std::uint32_t> expected; // every adapter's own address must have asked
        for (const auto& target : BuildDiscoveryTargets(port)) expected.insert(target.sin_addr.s_addr);
        assert(expected.size() >= 2 && hellos == 0); // nobody answered: nothing joined
        std::cout << "search reached the host from " << searched.size() << " local addresses, " << expected.size() << " targets" << std::endl;
        for (const auto address : searched) { char text[32]{}; inet_ntop(AF_INET, &address, text, sizeof(text)); std::cout << "  asked from " << text << std::endl; }
        assert(searched.size() + 2 >= expected.size()); // 255.255.255.255 and the second loopback address repeat one

        answer(asked, 4, AmalurNet::ProtocolVersion);
        pump(50, [](const Packet&, const sockaddr_in&) {});
        assert(NetworkManager::GetStatusText() == "That game is full" && hellos == 0);
        answer(asked, 1, AmalurNet::ProtocolVersion + 1);
        pump(50, [](const Packet&, const sockaddr_in&) {});
        assert(NetworkManager::GetStatusText() == "Host uses a different mod version" && hellos == 0);

        // Answers over every route at once: exactly one address is joined.
        std::set<std::uint32_t> joinedAt; bool welcomed = false;
        pump(1500, [&](const Packet& in, const sockaddr_in& from)
        {
            if (in.Type == PacketType::DiscoveryRequest) answer(from, 1, AmalurNet::ProtocolVersion);
            if (in.Type != PacketType::Hello) return;
            joinedAt.insert(from.sin_addr.s_addr);
            Packet out{}; out.MagicValue = AmalurNet::Magic; out.Version = AmalurNet::ProtocolVersion; out.Type = PacketType::Welcome;
            out.PlayerId = 2; out.SessionId = 77; out.ConnectionId = in.ConnectionId;
            sendto(fake, reinterpret_cast<const char*>(&out), sizeof(out), 0, reinterpret_cast<const sockaddr*>(&from), sizeof(from)); welcomed = true;
        });
        assert(welcomed && joinedAt.size() == 1 && hellos == 1 && NetworkManager::GetLocalPlayerId() == 2);

        // The real host explains a refusal to other versions, and never shares its port.
        NetworkManager::Disconnect(); assert(NetworkManager::Host(0));
        const auto hostPort = g_localBoundPort;
        sockaddr_in to{}; to.sin_family = AF_INET; to.sin_port = htons(hostPort); to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        Packet old{}; old.MagicValue = AmalurNet::Magic; old.Version = AmalurNet::ProtocolVersion - 1; old.Type = PacketType::Hello;
        sendto(fake, reinterpret_cast<const char*>(&old), sizeof(old), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
        bool told = false;
        pump(100, [&](const Packet& in, const sockaddr_in&) { told |= in.Type == PacketType::DiscoveryResponse && in.Version == AmalurNet::ProtocolVersion; });
        assert(told && g_peers.empty());
        closesocket(fake);
        const SOCKET busy = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); any = {}; any.sin_family = AF_INET;
        assert(bind(busy, reinterpret_cast<sockaddr*>(&any), sizeof(any)) == 0);
        size = sizeof(any); getsockname(busy, reinterpret_cast<sockaddr*>(&any), &size);
        assert(!NetworkManager::Host(ntohs(any.sin_port)) && NetworkManager::GetMode() == NetworkManager::Mode::Offline);
        closesocket(busy);
        std::cout << "PASS: search on every adapter, single join, full/version answers, exclusive host port\n";
    }
    NetworkManager::Shutdown();
    puts("PASS: production UDP handshake, endpoint/session checks, roster recovery, sequencing, visual transfer, archive validation");
    return 0;
}
