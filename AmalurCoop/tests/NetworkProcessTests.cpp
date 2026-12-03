// Two separate OS processes, actual production UDP; game services are mocked.
#define main ExistingNetworkUnitTests
#include "NetworkTests.cpp"
#undef main
#include <fstream>

std::vector<std::uint8_t> ProcessArchive() {
    auto bytes=MakeArchive(false);
    CharacterVisualArchive::Write32(bytes,CharacterVisualArchive::MaterialTag);
    for(unsigned i=0;i<13;++i) CharacterVisualArchive::Write32(bytes,i);
    return bytes;
}
void Seed(bool host) {
    sockaddr_in bound{};int length=sizeof(bound);
    assert(getsockname(g_socket,reinterpret_cast<sockaddr*>(&bound),&length)==0);
    assert(NetworkManager::GetStats().BoundPort==ntohs(bound.sin_port) && ntohs(bound.sin_port));
    PositionTracker::fixtureHasPosition = true;
    g_hasLocalSnapshot = true;
    g_localSnapshot.DefinitionHandle = 123;
    g_localSnapshot.SpaceKey = 456;
    g_localSnapshot.Revision = 1;
    g_localSnapshot.Vitals.Health = host ? 75 : 50;
    g_localSnapshot.Vitals.MaxHealth = 100;
    strcpy_s(g_localSnapshot.Vitals.Name, host ? "Host Hero" : "Client Hero");
    g_localVisual = ProcessArchive(); g_localVisualRevision = 1;
}
int main(int argc,char** argv) {
    assert(argc>=3 && argc<=5);
    const bool abrupt = argc==5 && std::string(argv[4])=="abrupt";
    const bool host = std::string(argv[1])=="host";
    const std::string dir=argv[2];
    NetworkManager::Initialize();
    unsigned port=0;
    if(host) {
        assert(NetworkManager::Host(0));
        sockaddr_in bound{};int size=sizeof(bound);
        assert(getsockname(g_socket,reinterpret_cast<sockaddr*>(&bound),&size)==0);
        assert(NetworkManager::GetStats().BoundPort==ntohs(bound.sin_port));
        std::ofstream(dir+"/port.txt") << NetworkManager::GetStats().BoundPort;
    } else {
        if(argc>=4) port=static_cast<unsigned>(std::stoul(argv[3]));
        else std::ifstream(dir+"/port.txt")>>port;
        assert(port && port<=65535);
        assert(NetworkManager::Join("127.0.0.1",static_cast<unsigned short>(port)));
    }
    std::set<unsigned> seenPeers;
    for(unsigned round=0;round<(host?1u:2u);++round) {
    if(round) {assert(NetworkManager::Join("127.0.0.1",static_cast<unsigned short>(port)));}
    Seed(host);
    bool peerState=false,visual=false,motion=false,world=false,journal=false,departed=false;
    unsigned sent=0;ULONGLONG nextSend=0;
    auto start=GetTickCount64();
    while(GetTickCount64()-start < (host ? 40000u : 12000u)) {
        const auto now=GetTickCount64();
        if(host) {
            NetworkManager::WorldActorObservation actor{};
            actor.SpaceKey=456;actor.EntityKey=99;actor.Position={10,20,30};actor.Health=42;actor.MaxHealth=100;
            actor.Motion.Count=1;auto& track=actor.Motion.Tracks[0];track.Hash=123;track.Onset=42;track.Group=7;
            float speed=1;std::memcpy(&track.SpeedBits,&speed,4);
            track.Animation.RigKey=100;track.Animation.CatalogKey=200;
            track.Animation.SelectedVariants=1;track.Animation.Variants[0]=2;
            NetworkManager::PublishWorldActors({actor});
            AmalurNet::QuestJournal j;j.Tracked=1;
            for(unsigned i=1;i<=121;++i)j.Records.push_back({i,1,3});
            NetworkManager::PublishQuestJournal(j);
        }
        if(NetworkManager::GetLocalPlayerId() && now>=nextSend) {
            NetworkManager::MotionEventPacket m{};m.SpaceKey=456;m.MotionHash=123;m.RequestedVariant=-1;
            m.PacketSequence=++sent;m.Animation.RigKey=100;m.Animation.ResourceKeyA=200;
            float speed=1;std::memcpy(&m.ParameterA,&speed,4);
            assert(NetworkManager::SendMotionEvent(m));nextSend=now+100;
        }
        NetworkManager::Update();
        for(const auto& peer:NetworkManager::GetPeers()) {
            seenPeers.insert(peer.PlayerId);
            if(peer.HasSnapshot && peer.HasTransform) {
                assert(peer.Snapshot.SpaceKey==456 && peer.Snapshot.Vitals.Health==(host?50u:75u));
                assert(std::string(peer.Snapshot.Vitals.Name)==(host?"Client Hero":"Host Hero"));
                peerState=true;
            }
            std::uint32_t revision=0;std::vector<std::uint8_t> bytes;
            if(NetworkManager::GetVisualState(peer.PlayerId,revision,bytes)) {assert(bytes==ProcessArchive());visual=true;}
        }
        NetworkManager::MotionEventPacket m;
        while(NetworkManager::PopMotionEvent(m)) {assert(m.MotionHash==123 && m.SpaceKey==456);motion=true;}
        if(!host) {
            for(const auto& actor:NetworkManager::GetHostWorldActors()) {
                assert(actor.EntityKey==99 && actor.Health==42 && actor.Position.X==10);
                assert(actor.Motion.Count==1 && actor.Motion.Tracks[0].Hash==123);world=true;
            }
            AmalurNet::QuestJournal j;
            if(NetworkManager::GetHostQuestJournal(j)) {assert(j.Records.size()==121 && j.Tracked==1 && j.Records.back().Stage==3);journal=true;}
        } else if(peerState && std::ifstream(dir+"/client-done.txt").good() && NetworkManager::GetPeers().empty()) {departed=true;break;}
        if(!host && now-start>=4000 && peerState && visual && motion && world && journal) break;
        Sleep(5);
    }
    printf("state=%d visual=%d motion=%d world=%d journal=%d peers=%u sent=%llu received=%llu dropped=%llu\n",peerState,visual,motion,world,journal,(unsigned)NetworkManager::GetPeers().size(),NetworkManager::GetStats().PacketsSent,NetworkManager::GetStats().PacketsReceived,NetworkManager::GetStats().DroppedPackets);fflush(stdout);
    assert(peerState && visual && motion);
    if(!host) {
        assert(world && journal);
        if(round==1 && abrupt) {
            {std::ofstream done(dir+"/client-done.txt");done<<"abrupt";}
            puts("PASS client state before abrupt exit without Goodbye");fflush(stdout);
            std::_Exit(0);
        }
        NetworkManager::Disconnect();
        if(round==1) std::ofstream(dir+"/client-done.txt")<<"done";
        else Sleep(500);
    } else {assert(departed);assert(seenPeers.size()==2);}
    }
    NetworkManager::Shutdown();
    puts(host?"PASS host process: bidirectional player transform/vitals/name/visual/motion; two joins with distinct IDs and departure cleanup":"PASS client process: bidirectional player state, NPC pose/health/animation, 121-entry multipart quest journal, repeated after reconnect");
}
