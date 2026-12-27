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
    unsigned hostTarget=75,hostActions=0;
    // PvP: exact totals must survive loss, duplication and resends.
    unsigned struckHost=0;std::set<unsigned> struckBack,summoned;
    if(host) NetworkManager::SetPvP(true);
    for(unsigned round=0;round<(host?1u:2u);++round) {
    if(round) {assert(NetworkManager::Join("127.0.0.1",static_cast<unsigned short>(port)));}
    Seed(host);
    bool peerState=false,visual=false,motion=false,world=false,journal=false,departed=false;
    bool sawNpc=false, sawEnemy=false, sawBossAlive=false, sawBossDead=false;
    unsigned strikes=0,struckMe=0,summons=0;bool pvp=false;
    unsigned sent=0,hits=0,targetStart=0;bool targetDone=false;ULONGLONG nextSend=0,bossStart=0;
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
            auto enemy=actor;
            enemy.EntityKey=100;enemy.NamedRuntimeActor=true;enemy.RuntimeRigKey=100;
            enemy.Position.X=20;enemy.Health=75;
            auto boss=enemy;
            boss.EntityKey=101;boss.Position.X=30;boss.MaxHealth=10000;
            // Alive until the first client has had time to see it, however late it starts.
            if(!bossStart && !NetworkManager::GetPeers().empty())bossStart=now;
            boss.Health=!bossStart || now-bossStart<4000 ? 6000 : 0;
            // Same type as the boss, distinct instance; the client whittles it down.
            enemy.TypeKey=boss.TypeKey=777;enemy.Creature=true;
            auto target=enemy;target.EntityKey=102;target.Position.X=40;target.Health=hostTarget;
            std::vector<NetworkManager::WorldAction> actions;NetworkManager::PopWorldActions(actions);
            for(const auto& action:actions) {
                assert(action.SpaceKey==456 && action.EntityKey==102 && action.Kind==AmalurNet::WorldActionKind::Damage && action.Amount==5 && !action.Flag);
                hostTarget-=5;++hostActions;
            }
            NetworkManager::PublishWorldActors({actor,enemy,boss,target});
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
        {
            std::uint32_t attacker=0;const auto amount=NetworkManager::TakeStrikes(attacker);
            if(host) {struckHost+=amount;assert(!amount || attacker>=2);}
            else {struckMe+=amount;assert(!amount || attacker==1);assert(struckMe<=8);}
            if(host) for(const auto& peer:NetworkManager::GetPeers()) if(peer.HasSnapshot && peer.HasTransform) {
                if(struckBack.insert(peer.PlayerId).second) {assert(NetworkManager::ReportStrike(peer.PlayerId,3));assert(NetworkManager::ReportStrike(peer.PlayerId,5));}
                if(summoned.insert(peer.PlayerId).second) assert(NetworkManager::Summon(peer.PlayerId));
            }
            if(!host) {
                pvp=pvp || NetworkManager::GetPvP();summons+=NetworkManager::TakeSummon();assert(summons<=1);
                if(pvp && peerState && strikes<3) strikes+=NetworkManager::ReportStrike(1,7);
            }
        }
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
        if(!host && targetStart && hits<5) {
            const NetworkManager::WorldAction hit{AmalurNet::WorldActionKind::Damage,456,102,5,false};
            hits+=NetworkManager::ReportWorldAction(hit);
        }
        NetworkManager::MotionEventPacket m;
        while(NetworkManager::PopMotionEvent(m)) {assert(m.MotionHash==123 && m.SpaceKey==456);motion=true;}
        if(!host) {
            for(const auto& actor:NetworkManager::GetHostWorldActors()) {
                assert(actor.Motion.Count==1 && actor.Motion.Tracks[0].Hash==123);
                switch(actor.EntityKey) {
                    case 99: assert(!actor.NamedRuntimeActor && actor.Health==42 && actor.Position.X==10);sawNpc=true;break;
                    case 100: assert(actor.NamedRuntimeActor && actor.RuntimeRigKey==100 && actor.Health==75 && actor.Position.X==20);sawEnemy=actor.TypeKey==777 && actor.Creature;break;
                    case 101:
                        assert(actor.NamedRuntimeActor && actor.RuntimeRigKey==100 && actor.MaxHealth==10000 && actor.Position.X==30);
                        if(actor.Health==0)sawBossDead=true;
                        else {assert(actor.Health==6000 && !sawBossDead);sawBossAlive=true;}
                        break;
                    case 102:
                        // Exactly five hits, despite loss, duplication and resends.
                        assert(actor.TypeKey==777 && actor.Position.X==40);
                        if(!targetStart)targetStart=actor.Health;
                        assert(actor.Health+25>=targetStart);
                        targetDone=hits==5 && actor.Health+25==targetStart;
                        break;
                    default: assert(false);
                }
                world=sawNpc && sawEnemy && sawBossDead && targetDone && (round!=0 || sawBossAlive);
            }
            AmalurNet::QuestJournal j;
            if(NetworkManager::GetHostQuestJournal(j)) {assert(j.Records.size()==121 && j.Tracked==1 && j.Records.back().Stage==3);journal=true;}
        } else if(peerState && std::ifstream(dir+"/client-done.txt").good() && NetworkManager::GetPeers().empty()) {departed=true;break;}
        if(!host && now-start>=4000 && strikes==3 && struckMe==8 && summons==1 && peerState && visual && motion && world && journal) break;
        Sleep(5);
    }
    printf("state=%d visual=%d motion=%d world=%d journal=%d peers=%u sent=%llu received=%llu dropped=%llu\n",peerState,visual,motion,world,journal,(unsigned)NetworkManager::GetPeers().size(),NetworkManager::GetStats().PacketsSent,NetworkManager::GetStats().PacketsReceived,NetworkManager::GetStats().DroppedPackets);fflush(stdout);
    if(!host) printf("npc=%d enemy=%d bossAlive=%d bossDead=%d targetDone=%d targetStart=%u hits=%u strikes=%u struckMe=%u summons=%u pvp=%d\n",sawNpc,sawEnemy,sawBossAlive,sawBossDead,targetDone,targetStart,hits,strikes,struckMe,summons,pvp);
    else printf("hostTarget=%u hostActions=%u struckHost=%u\n",hostTarget,hostActions,struckHost);
    fflush(stdout);
    assert(peerState && visual && motion);
    if(!host) {
        assert(world && journal);assert(strikes==3 && struckMe==8 && summons==1);
        if(round==1 && abrupt) {
            {std::ofstream done(dir+"/client-done.txt");done<<"abrupt";}
            puts("PASS client state before abrupt exit without Goodbye");fflush(stdout);
            std::_Exit(0);
        }
        NetworkManager::Disconnect();
        if(round==1) std::ofstream(dir+"/client-done.txt")<<"done";
        else Sleep(500);
    } else {assert(departed);assert(hostActions==10 && hostTarget==25);assert(struckHost==42);assert(seenPeers.size()==2);}
    }
    NetworkManager::Shutdown();
    puts(host?"PASS host process: bidirectional player transform/vitals/name/visual/motion; two joins with distinct IDs and departure cleanup":"PASS client process: bidirectional player state, NPC pose/health/animation, 121-entry multipart quest journal, repeated after reconnect");
}
