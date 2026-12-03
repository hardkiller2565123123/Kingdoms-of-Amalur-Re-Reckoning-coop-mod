// Runs the production world application loop. Native engine services are mocked.
#include <Windows.h>
static ULONGLONG fixtureNow=1000;
#define GetTickCount64() fixtureNow
#include "../WorldActorSync.cpp"
#include <array>
#include <cassert>
#include <cstdio>

namespace Fixture {
struct Actor {std::array<unsigned char,512> object{},location{},render{};};
Actor local,npc;
unsigned handle=2, key=99, moved=0, published=0, motion=0, health=0, released=0, cleared=0;
bool contention=false;
std::vector<NetworkManager::PeerInfo> peers;
unsigned joinGeneration=1;
NetworkManager::Mode mode=NetworkManager::Mode::Client;
std::vector<NetworkManager::WorldActorObservation> host;
uintptr_t ptr(Actor& a){return reinterpret_cast<uintptr_t>(a.object.data());}
uintptr_t loc(Actor& a){return reinterpret_cast<uintptr_t>(a.location.data());}
uintptr_t render(Actor& a){return reinterpret_cast<uintptr_t>(a.render.data());}
void init(Actor& a){unsigned space=12;std::memcpy(a.object.data()+0xEC,&space,4);float one=1;std::memcpy(a.location.data()+0x40,&one,4);}
int __fastcall move(void* component,void*,const void* position){++moved;std::memcpy(static_cast<char*>(component)+0x24,position,16);std::memcpy(static_cast<char*>(component)+0x54,position,16);return 1;}
void __fastcall publish(void*,void*,unsigned){++published;}
NetworkManager::Vec3 position(){NetworkManager::Vec3 v;std::memcpy(&v,npc.location.data()+0x24,sizeof(v));return v;}
}
namespace EngineRuntime {
uintptr_t RuntimeAddress(uintptr_t a){return a==0xF5DD50?reinterpret_cast<uintptr_t>(&Fixture::move):reinterpret_cast<uintptr_t>(&Fixture::publish);}
bool ReadBytes(uintptr_t a,void* p,std::size_t n){
 if(a==reinterpret_cast<uintptr_t>(&Fixture::move)){const unsigned char bytes[]{0x83,0xEC,0x0C,0x53,0x55,0x56,0x57};assert(n==sizeof(bytes));std::memcpy(p,bytes,n);return true;}
 for(auto* actor:{&Fixture::local,&Fixture::npc}) for(auto* buffer:{&actor->object,&actor->location,&actor->render}) {
  auto start=reinterpret_cast<uintptr_t>(buffer->data());if(a>=start && a+n<=start+buffer->size()){std::memcpy(p,reinterpret_cast<void*>(a),n);return true;}}
 return false;
}
uintptr_t ResolveActorHandle(std::uint32_t h){return h==1?Fixture::ptr(Fixture::local):h==Fixture::handle?Fixture::ptr(Fixture::npc):0;}
bool ReadWorldClock(std::uint32_t&){return false;}
bool AlignWorldClock(std::uint32_t){return false;}
bool IsActiveObject(uintptr_t o){return o==Fixture::ptr(Fixture::npc)||o==Fixture::ptr(Fixture::local);}
uintptr_t GetComponent(uintptr_t o,unsigned id,bool){auto& a=o==Fixture::ptr(Fixture::local)?Fixture::local:Fixture::npc;return id==6?Fixture::loc(a):id==7?Fixture::render(a):0;}
std::uint32_t GetActorDefinitionHandle(uintptr_t){return 12;}
std::uint32_t GetActorSpaceKey(std::uint32_t){return 456;}
uintptr_t GetPersistentActorTable(std::uint32_t& count){count=3;return 100;}
bool GetPersistentActorAt(std::uint32_t index,std::uint32_t& key,std::uint32_t& handle){key=Fixture::key;handle=Fixture::handle;return index==2;}
bool GetActorHealth(uintptr_t,std::uint32_t& hp,std::uint32_t& max){hp=50;max=100;return true;}
bool ApplyLivingActorHealth(std::uint32_t h,uintptr_t o,std::uint32_t hp,std::uint32_t max){assert(h==2&&o==Fixture::ptr(Fixture::npc)&&hp==42&&max==100);++Fixture::health;return true;}
}
namespace NetworkManager {
bool ExchangeWorldClock(std::uint32_t,std::uint32_t&){return false;}
Mode GetMode(){return Fixture::mode;}
std::vector<PeerInfo> GetPeers(){return Fixture::peers;}
std::uint32_t GetJoinGeneration(){return Fixture::joinGeneration;}
std::vector<WorldActorObservation> GetHostWorldActors(){return Fixture::host;}
bool GetHostWorldActors(std::vector<WorldActorObservation>& out){if(Fixture::contention)return false;out=Fixture::host;return true;}
void PublishWorldActors(const std::vector<WorldActorObservation>&){}
}
namespace PositionTracker {
uintptr_t GetRuntimeObject(){return Fixture::ptr(Fixture::local);}
std::uint32_t GetObjectHandle(){return 1;}
Vec3 GetPosition(){return {};}
}
namespace RemotePlayerManager {
std::vector<std::uint32_t> GetActiveProxyPlayerIds(){return {};}
ProxyDiagnostics GetProxyDiagnostics(std::uint32_t){return {};}
}
namespace MotionReplication {
bool HasWorldController(uintptr_t){return true;}
bool CaptureWorldActor(uintptr_t,AmalurNet::WorldMotionState&){return false;}
bool ApplyWorldActor(uintptr_t o,std::uint32_t h,std::uint32_t space,const AmalurNet::WorldMotionState&,std::uint64_t){assert(o==Fixture::ptr(Fixture::npc)&&h==2&&space==12);++Fixture::motion;return true;}
void ClearWorldActors(){++Fixture::cleared;}
void ReleaseWorldActor(std::uint32_t h){assert(h==2);++Fixture::released;}
}
namespace Logger {void WriteFormat(Level,const char*,...){} }

int main(){
 using namespace Fixture;
 init(local);init(npc);
 bindings[99]={2,2,true};
 NetworkManager::WorldActorObservation actor{};actor.EntityKey=99;actor.SpaceKey=456;
 actor.Position={100,200,300};actor.HasRotation=true;actor.Rotation[2]=1;actor.Rotation[3]=0;
 actor.Health=42;actor.MaxHealth=100;actor.Sequence=1;actor.ReceivedAtMs=fixtureNow;
 host={actor};
 auto frame=[](){UpdateActors(NetworkManager::Mode::Client,456,12,{1},fixtureNow);};
 frame();assert(position().X==100 && position().Y==200 && position().Z==300);
 assert(moved==1 && published==1 && motion==1 && health==1);
 auto matrix=WorldActorSync::PrepareRenderMatrix(render(npc));assert(matrix && *reinterpret_cast<float*>(matrix)==100);
 fixtureNow+=100;host[0].Position.X=110;host[0].ReceivedAtMs=fixtureNow;frame();
 assert(position().X>100 && position().X<110 && health==1);
 fixtureNow+=100;host[0].Position.X=10000;host[0].ReceivedAtMs=fixtureNow;frame();assert(position().X==10000);
 // The worker receives a sample after the frame starts but before the roster copy.
 const auto frameStart=fixtureNow++;
 host[0].ReceivedAtMs=fixtureNow;
 UpdateActors(NetworkManager::Mode::Client,456,12,{1},frameStart);
 assert(!poses.empty() && !renderLeases.empty());
 // Continuing to render the old pose must not mask a gap between network samples.
 fixtureNow+=1490;frame();fixtureNow+=20;
 host[0].ReceivedAtMs=fixtureNow;host[0].Position.X=10010;frame();assert(position().X==10010);
 // Contention retains state, whereas an authoritative empty roster releases it.
 contention=true;unsigned before=moved;frame();assert(moved==before&&!renderLeases.empty());contention=false;
 host.clear();frame();assert(poses.empty()&&renderLeases.empty()&&cleared==1);
 host={actor};host[0].ReceivedAtMs=fixtureNow;frame();assert(position().X==100);
 // Resource identity changes must release the old actor without mutating a replacement.
 key=100;before=moved;frame();assert(moved==before && poses.empty() && renderLeases.empty() && released);key=99;
 host[0].ReceivedAtMs=fixtureNow;frame();
 fixtureNow+=1600;before=moved;frame();assert(moved==before&&renderLeases.empty());
 // Excluded player handles never enter native position/health/motion mutation.
 host[0].ReceivedAtMs=fixtureNow;before=moved;
 UpdateActors(NetworkManager::Mode::Client,456,12,{1,2},fixtureNow);assert(moved==before);
 // Same mode/space/local character, but a new explicit Join: discard the old session.
 WorldActorSync::Pump();WorldActorSync::Pump();assert(!poses.empty());
 ++joinGeneration;before=moved;WorldActorSync::Pump();
 assert(poses.empty()&&renderLeases.empty()&&moved==before);
 WorldActorSync::Pump();assert(!poses.empty());
 // With more actors than fit in a roster, include NPCs near the client.
 NetworkManager::PeerInfo peer{};
 peer.HasSnapshot=peer.HasTransform=peer.Connected=true;
 peer.Snapshot.SpaceKey=456;peer.Snapshot.DefinitionHandle=1;
 peer.Position.X=10000;peer.LastTransformMs=fixtureNow;peers={peer};
 std::vector<NetworkManager::WorldActorObservation> census;
 for(unsigned i=1;i<=129;++i) {
     NetworkManager::WorldActorObservation sample{};
     sample.EntityKey=i;sample.Position.X=i==129?10000.0f:float(i);
     census.push_back(sample);
 }
 auto select=[&](){bindings.clear();for(const auto& sample:census) bindings[sample.EntityKey]={0,2,true};SelectHostActors(census,456);};
 select();assert(bindings.size()==128 && bindings.count(129) && !bindings.count(128));
 peers[0].Snapshot.SpaceKey=789;select();assert(!bindings.count(129));
 peers[0].Snapshot.SpaceKey=456;peers[0].LastTransformMs=fixtureNow-1501;
 select();assert(!bindings.count(129));
 puts("PASS production world application: immediate join alignment, smooth movement, teleport snap, pose publication, motion/health dispatch, roster removal, contention, stale/identity/player exclusion, same-world reconnect reset");
}
