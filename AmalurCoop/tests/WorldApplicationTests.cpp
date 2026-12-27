// Runs the production world application loop. Native engine services are mocked.
#include <Windows.h>
static ULONGLONG fixtureNow=1000;
#define GetTickCount64() fixtureNow
#define AMALUR_MOTION_TEST_CLOCK (static_cast<std::int64_t>(fixtureNow)*1000)
#include "../src/world/WorldActorSync.cpp"
#include <array>
#include <cassert>
#include <cstdio>

namespace Fixture {
struct Actor {std::array<unsigned char,512> object{},location{},render{};};
Actor local,npc;
// Spawned creatures: slots 10.., several of one type, with mutable health.
std::vector<std::uint32_t> factions{3};unsigned factionChanges=0,credited=99;int relation=0;
struct Creature {Actor body;int regen=30;unsigned handle=0,hp=0,max=0;bool active=false,item=false,brain=true;};
std::array<Creature,8> pack;
bool packWorld=false, spawnWorks=true;
unsigned spawns=0, destroys=0;
std::vector<NetworkManager::WorldAction> reported, incoming;
bool reportAccepted=true;
unsigned handle=2, key=99, moved=0, published=0, motion=0, health=0, released=0, cleared=0;
bool runtimeOnly=false, hasVitals=true;
bool contention=false;
bool hasGateway=false, gatewayOpen=false;
unsigned gatewayChanges=0, deaths=0;
std::vector<NetworkManager::WorldActorObservation> publishedActors;
bool hasClock=false;
std::uint32_t localTicks=0, hostTicks=0, clockCorrections=0;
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
Creature* creature(uintptr_t o){for(auto& c:pack)if(c.active && o==ptr(c.body))return &c;return nullptr;}
Creature& add(unsigned i,unsigned type,float x,unsigned hp){
 auto& c=pack[i];c=Creature{};init(c.body);c.handle=(0x10000*(i+1))|(10+i);c.hp=hp;c.max=100;c.active=true;
 std::memcpy(c.body.object.data()+0x30,&type,4);std::memcpy(c.body.location.data()+0x24,&x,4);return c;}
float x(unsigned i){float v;std::memcpy(&v,pack[i].body.location.data()+0x24,4);return v;}
NetworkManager::Vec3 position(){NetworkManager::Vec3 v;std::memcpy(&v,npc.location.data()+0x24,sizeof(v));return v;}
}
namespace EngineRuntime {
uintptr_t RuntimeAddress(uintptr_t a){return a==0xF5DD50?reinterpret_cast<uintptr_t>(&Fixture::move):reinterpret_cast<uintptr_t>(&Fixture::publish);}
bool ReadBytes(uintptr_t a,void* p,std::size_t n){
 if(a==reinterpret_cast<uintptr_t>(&Fixture::move)){const unsigned char bytes[]{0x83,0xEC,0x0C,0x53,0x55,0x56,0x57};assert(n==sizeof(bytes));std::memcpy(p,bytes,n);return true;}
 for(auto* actor:{&Fixture::local,&Fixture::npc}) for(auto* buffer:{&actor->object,&actor->location,&actor->render}) {
  auto start=reinterpret_cast<uintptr_t>(buffer->data());if(a>=start && a+n<=start+buffer->size()){std::memcpy(p,reinterpret_cast<void*>(a),n);return true;}}
 for(auto& c:Fixture::pack) for(auto* buffer:{&c.body.object,&c.body.location,&c.body.render}) {
  auto start=reinterpret_cast<uintptr_t>(buffer->data());if(c.active && a>=start && a+n<=start+buffer->size()){std::memcpy(p,reinterpret_cast<void*>(a),n);return true;}}
 return false;
}
uintptr_t ResolveActorHandle(std::uint32_t h){for(auto& c:Fixture::pack)if(c.active && c.handle==h)return Fixture::ptr(c.body);return h==1?Fixture::ptr(Fixture::local):h==Fixture::handle?Fixture::ptr(Fixture::npc):0;}
std::uint32_t GetRuntimeActorSlotCount(){if(Fixture::packWorld)return 18;return Fixture::runtimeOnly ? 3 : 0;}
std::uint32_t GetRuntimeActorHandleAt(std::uint32_t i){if(Fixture::packWorld)return i>=10&&i<18&&Fixture::pack[i-10].active?Fixture::pack[i-10].handle:0;return Fixture::runtimeOnly && i==2 ? Fixture::handle : 0;}
bool IsLoadingScreenUp(){return false;}
bool ReadGatewayOpen(uintptr_t object,bool& open){
 if(!Fixture::hasGateway || object!=Fixture::ptr(Fixture::npc)) return false;
 open=Fixture::gatewayOpen;return true;
}
bool SetGatewayOpen(std::uint32_t handle,uintptr_t object,bool open){
 bool current=false;
 if(handle!=Fixture::handle || !ReadGatewayOpen(object,current))return false;
 if(current!=open){Fixture::gatewayOpen=open;++Fixture::gatewayChanges;}
 return true;
}
bool ReadWorldClock(std::uint32_t& ticks){ticks=Fixture::localTicks;return Fixture::hasClock;}
bool AlignWorldClock(std::uint32_t ticks){Fixture::localTicks=ticks;++Fixture::clockCorrections;return true;}
bool IsActiveObject(uintptr_t o){return Fixture::creature(o)|| o==Fixture::ptr(Fixture::npc)||o==Fixture::ptr(Fixture::local);}
uintptr_t GetComponent(uintptr_t o,unsigned id,bool){if(auto* c=Fixture::creature(o))return id==1?o:id==6?Fixture::loc(c->body):id==7?Fixture::render(c->body):id==10?(c->item?o:0):id==14?(c->brain?o:0):0;auto& a=o==Fixture::ptr(Fixture::local)?Fixture::local:Fixture::npc;if(id==1 && Fixture::hasVitals)return Fixture::ptr(a);return id==6?Fixture::loc(a):id==7?Fixture::render(a):0;}
std::uint32_t GetActorDefinitionHandle(uintptr_t){return 12;}
std::uint32_t GetActorSpaceKey(std::uint32_t){return 456;}
uintptr_t GetPersistentActorTable(std::uint32_t& count){count=3;return 100;}
bool GetPersistentActorAt(std::uint32_t index,std::uint32_t& key,std::uint32_t& handle){key=Fixture::key;handle=Fixture::handle;return !Fixture::packWorld && !Fixture::runtimeOnly && index==2;}
bool SpawnActor(std::uint32_t type,const float (&at)[3],std::uint32_t reference,std::uint32_t& handle){
 assert(reference==1);if(!Fixture::spawnWorks)return false;
 for(unsigned i=0;i<Fixture::pack.size();++i)if(!Fixture::pack[i].active){handle=Fixture::add(i,type,at[0],100).handle;++Fixture::spawns;return true;}
 return false;}
bool DestroyActor(std::uint32_t handle,uintptr_t object){
 auto* c=Fixture::creature(object);if(!c || c->handle!=handle)return false;c->active=false;++Fixture::destroys;return true;}
bool GetActorFactions(uintptr_t o,std::uint32_t (&keys)[kMaxFactions],unsigned& count){auto* c=Fixture::creature(o);count=0;if(!c)return false;for(auto k:Fixture::factions)keys[count++]=k;return true;}
bool SetActorFactions(std::uint32_t h,uintptr_t o,const std::uint32_t* keys,unsigned count){assert(Fixture::creature(o)->handle==h);Fixture::factions.assign(keys,keys+count);++Fixture::factionChanges;return true;}
bool ExchangeActorRegeneration(uintptr_t o,std::int32_t value,std::int32_t& previous){auto* c=Fixture::creature(o);if(!c)return false;previous=c->regen;c->regen=value;return true;}
bool GetActorHealth(uintptr_t o,std::uint32_t& hp,std::uint32_t& max){if(auto* c=Fixture::creature(o)){hp=c->hp;max=c->max;return true;}if(!Fixture::hasVitals){hp=max=0;return false;}hp=50;max=100;return true;}
int GetActorRelation(uintptr_t,std::uint32_t){return Fixture::relation;}
std::uint32_t GetActorExperience(std::uint32_t,std::uint32_t){return 12;}
bool ApplyActorDeath(std::uint32_t h,uintptr_t o,std::uint32_t killer){Fixture::credited=killer;if(auto* c=Fixture::creature(o)){assert(c->handle==h);c->hp=0;return true;}assert(h==Fixture::handle && o==Fixture::ptr(Fixture::npc));++Fixture::deaths;return true;}
bool ApplyLivingActorHealth(std::uint32_t h,uintptr_t o,std::uint32_t hp,std::uint32_t max){if(auto* c=Fixture::creature(o)){assert(c->handle==h);if(!c->hp)return false;c->hp=ScaleLivingHealth(hp,max,c->max);return true;}assert(h==2&&o==Fixture::ptr(Fixture::npc)&&hp==42&&max==100);++Fixture::health;return true;}
}
namespace Config {Settings Get(){return {};}}
namespace NetworkManager {
bool ReportWorldAction(const WorldAction& action){if(!Fixture::reportAccepted)return false;Fixture::reported.push_back(action);return true;}
void PopWorldActions(std::vector<WorldAction>& actions){actions.swap(Fixture::incoming);Fixture::incoming.clear();}
bool ExchangeWorldClock(std::uint32_t space,std::uint32_t& ticks){assert(space==456);ticks=Fixture::hostTicks;return Fixture::hasClock;}
Mode GetMode(){return Fixture::mode;}
std::vector<PeerInfo> GetPeers(){return Fixture::peers;}
std::uint32_t GetJoinGeneration(){return Fixture::joinGeneration;}
// Samples are captured and received on the fixture's own clock.
std::vector<WorldActorObservation> GetHostWorldActors(){auto all=Fixture::host;for(auto& a:all)a.CapturedUs=a.ArrivedUs=static_cast<std::int64_t>(a.ReceivedAtMs)*1000;return all;}
bool GetHostWorldActors(std::vector<WorldActorObservation>& out){if(Fixture::contention)return false;out=GetHostWorldActors();return true;}
void PublishWorldActors(const std::vector<WorldActorObservation>& actors){Fixture::publishedActors=actors;}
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
std::uint32_t WorldRigKey(uintptr_t){return 123;}
bool HasWorldController(uintptr_t){return true;}
bool CaptureWorldActor(uintptr_t,AmalurNet::WorldMotionState&){return false;}
bool ApplyWorldActor(uintptr_t o,std::uint32_t h,std::uint32_t space,const AmalurNet::WorldMotionState&,std::uint64_t){if(Fixture::creature(o)||Fixture::packWorld)return true;assert(o==Fixture::ptr(Fixture::npc)&&h==2&&space==12);++Fixture::motion;return true;}
void ClearWorldActors(){++Fixture::cleared;}
void ReleaseWorldActor(std::uint32_t h){assert(h==2||Fixture::packWorld||h>=0x10000);++Fixture::released;}
}
namespace Logger {void WriteFormat(Level,const char*,...){} }

void PackTests(){
 using namespace Fixture;
 packWorld=true;hasGateway=false;peers.clear();mode=NetworkManager::Mode::Client;++joinGeneration;
 const unsigned wolf=5000;
 auto observe=[&](unsigned entity,float at,unsigned hp){
  NetworkManager::WorldActorObservation a{};a.EntityKey=entity;a.SpaceKey=456;a.Position.X=at;a.Health=hp;a.MaxHealth=100;
  a.NamedRuntimeActor=a.Creature=true;a.RuntimeRigKey=123;a.TypeKey=wolf;a.Sequence=1;return a;};
 auto run=[&](unsigned ms){for(unsigned t=0;t<ms;t+=50){fixtureNow+=50;for(auto& a:host){a.ReceivedAtMs=fixtureNow;++a.Sequence;}WorldActorSync::Pump();}};
 // Three identical enemies pair with the nearest counterpart, one each.
 add(0,wolf,100,100);add(1,wolf,300,100);add(2,wolf,500,100);
 add(3,wolf,101,100).item=true; // a carried item of the same type is never moved
 host={observe(901,510,80),observe(902,110,70),observe(903,310,60)};
 run(1500);
 assert(pack[0].hp==70 && pack[1].hp==60 && pack[2].hp==80 && pack[3].hp==100 && x(3)==101);
 assert(std::fabs(x(0)-110)<1 && std::fabs(x(1)-310)<1 && std::fabs(x(2)-510)<1);
 assert(reported.empty() && !spawns); // the mod's own corrections are not hits
 // The host regenerates its creatures; a followed copy must not.
 assert(!pack[0].regen && !pack[1].regen && !pack[2].regen && pack[3].regen==30);
 // A script changed sides on the host: applied once, then left alone.
 host[0].HasFactions=true;host[0].FactionCount=2;host[0].Factions[0]=7;host[0].Factions[1]=9;run(1000);
 assert(factionChanges==1 && factions==(std::vector<std::uint32_t>{7,9}));
 host[0].HasFactions=false;host[0].FactionCount=0;run(500);assert(factionChanges==1);
 // Pairs survive enemies walking past one another.
 host[1].Position.X=310;host[2].Position.X=110;run(1500);
 assert(pack[0].hp==70 && pack[1].hp==60 && std::fabs(x(0)-310)<1 && std::fabs(x(1)-110)<1);
 // A local hit is reported once, retried on contention, and not healed back.
 reportAccepted=false;pack[0].hp=50;run(50);reportAccepted=true;pack[0].hp=45;run(400);
 assert(reported.size()==1 && reported[0].EntityKey==902 && reported[0].Amount==25 && !reported[0].Flag && pack[0].hp==45);
 host[1].Health=30;run(100);assert(pack[0].hp==30 && reported.size()==1); // further host damage still lands
 host[1].Health=45;run(1500);assert(pack[0].hp==45 && reported.size()==1);
 // Unanswered hit: the host stays authoritative after the hold.
 pack[0].hp=40;run(1500);assert(reported.size()==2 && pack[0].hp==45);
 // Killing blow.
 pack[1].hp=0;run(100);assert(reported.size()==3 && reported[2].EntityKey==903 && reported[2].Flag && reported[2].Amount==60);
 host[2].Health=0;run(500);assert(pack[1].hp==0 && !spawns);
 // Host-only creature: created after a grace period, then paired and driven.
 host.push_back(observe(904,900,55));run(2000);assert(!spawns);run(3000);
 assert(spawns==1 && pack[4].active && pack[4].hp==55 && std::fabs(x(4)-900)<1);
 // Too far away, dead, or without behavior: never created.
 host.push_back(observe(905,90000,55));host.push_back(observe(906,900,0));
 host.push_back(observe(907,950,55));host.back().Creature=false;run(5000);assert(spawns==1);
 host.resize(4);
 // The game loads its own copy: it replaces the stand-in.
 add(5,wolf,1500,100);run(1500);assert(destroys==1 && !pack[4].active && pack[5].hp==55 && std::fabs(x(5)-900)<1);
 // Host-only again, then gone on the host: the stand-in is removed, natives stay.
 host.push_back(observe(908,1200,20));run(5000);assert(spawns==2 && pack[4].active && pack[4].hp==20);
 host.pop_back();run(4000);assert(destroys==2 && !pack[4].active && pack[0].active && pack[5].active);
 // Leaving the session removes stand-ins from the player's own world.
 host.push_back(observe(909,1200,20));run(5000);assert(spawns==3 && pack[4].active);
 mode=NetworkManager::Mode::Offline;WorldActorSync::Pump();assert(destroys==3 && !pack[4].active && pack[0].active);
 assert(pack[0].regen==30 && pack[5].regen==30); // native rate restored
 // Creation failure is not retried every frame.
 mode=NetworkManager::Mode::Client;++joinGeneration;spawnWorks=false;run(6000);assert(spawns==3);
 // Host publishes each instance separately and applies client requests.
 mode=NetworkManager::Mode::Host;host.clear();
 for(auto& c:pack)c.active=false;
 add(0,wolf,100,100);add(1,wolf,300,100);add(2,wolf,500,100).brain=false;run(1500);
 assert(publishedActors.size()==3);
 std::set<unsigned> keys;unsigned creatures=0;
 for(const auto& a:publishedActors){keys.insert(a.EntityKey);creatures+=a.Creature;assert(a.TypeKey==wolf && a.NamedRuntimeActor && a.RuntimeRigKey==123);}
 assert(keys.size()==3 && creatures==2);
 unsigned target=0;for(const auto& a:publishedActors)if(a.Position.X==300)target=a.EntityKey;
 NetworkManager::WorldAction hit{AmalurNet::WorldActionKind::Damage,456,target,30,false};
 incoming={hit};run(50);assert(pack[1].hp==70 && pack[0].hp==100);
 for(const auto& a:publishedActors)if(a.EntityKey==target)assert(a.Health==70); // answered in the same frame
 hit.SpaceKey=457;incoming={hit};run(50);assert(pack[1].hp==70);
 hit.SpaceKey=456;hit.EntityKey=target^1;incoming={hit};run(50);assert(pack[1].hp==70);
 unsigned earlier=0;while(WorldActorSync::TakeSharedExperience())++earlier;printf("earlier shared kills=%u\n",earlier);
 hit.EntityKey=target;hit.Amount=70;credited=99;incoming={hit};run(50);assert(pack[1].hp==0 && credited==1); // both players earn the kill
 assert(WorldActorSync::TakeSharedExperience()==12 && !WorldActorSync::TakeSharedExperience());
 credited=99;incoming={hit};run(50);assert(pack[1].hp==0 && credited==99 && !WorldActorSync::TakeSharedExperience());
 // No credit for a friend's death or one far away.
 pack[1].hp=5;relation=2;incoming={hit};run(50);assert(pack[1].hp==0 && credited==0 && !WorldActorSync::TakeSharedExperience());
 relation=0;credited=99;pack[1].hp=5;{float far_=9000;std::memcpy(pack[1].body.location.data()+0x24,&far_,4);}
 incoming={hit};run(50);assert(pack[1].hp==0 && credited==0);
 // Gates: the client's own lever reaches the host and is not slammed shut.
 packWorld=false;mode=NetworkManager::Mode::Client;++joinGeneration;hasVitals=false;hasGateway=true;gatewayOpen=false;reported.clear();
 for(auto& c:pack)c.active=false;
 NetworkManager::WorldActorObservation gate{};gate.EntityKey=key;gate.SpaceKey=456;gate.Gateway=AmalurNet::GatewayState::Closed;gate.Sequence=1;
 host={gate};run(1500);assert(!gatewayOpen && reported.empty());
 gatewayOpen=true;run(500);
 assert(gatewayOpen && reported.size()==1 && reported[0].Kind==AmalurNet::WorldActionKind::Gateway && reported[0].Flag && reported[0].EntityKey==key);
 host[0].Gateway=AmalurNet::GatewayState::Open;run(3000);assert(gatewayOpen && reported.size()==1);
 host[0].Gateway=AmalurNet::GatewayState::Closed;run(500);assert(!gatewayOpen && reported.size()==1);
 mode=NetworkManager::Mode::Host;run(1500);
 incoming={{AmalurNet::WorldActionKind::Gateway,456,key,0,true}};run(50);assert(gatewayOpen);
 puts("PASS pack instances, local hits, gates, host-only creature lifecycle");
}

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
 host[0].ReceivedAtMs=fixtureNow;host[0].Position.X=10010;
 for(int i=0;i<25;++i){frame();fixtureNow+=16;}
 assert(position().X==10010);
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
 host[0].Health=0;++host[0].Sequence;WorldActorSync::Pump();
 ++host[0].Sequence;WorldActorSync::Pump();assert(deaths==1);
 host[0].Health=42;++host[0].Sequence;WorldActorSync::Pump();
 static_assert(EngineRuntime::ScaleLivingHealth(20,100,500)==100);
 static_assert(EngineRuntime::ScaleLivingHealth(1,500,10)==1);
 static_assert(EngineRuntime::ScaleLivingHealth(0,500,10)==0);
 // Midnight wrap should use the short distance between clock readings.
 hasClock=true;localTicks=AmalurNet::WorldDayTicks-30000;hostTicks=20000;
 fixtureNow+=250;WorldActorSync::Pump();assert(clockCorrections==0);
 hostTicks=3600000;fixtureNow+=250;WorldActorSync::Pump();
 assert(clockCorrections==1 && localTicks==hostTicks);
 fixtureNow+=250;WorldActorSync::Pump();assert(clockCorrections==1);
 hasClock=false;
 runtimeOnly=true;
 std::memcpy(npc.object.data()+0x30,&key,4);
 ++joinGeneration;host[0].NamedRuntimeActor=true;host[0].RuntimeRigKey=123;host[0].TypeKey=key;host[0].EntityKey=7001;
 host[0].ReceivedAtMs=fixtureNow;host[0].Position.X=800;
 WorldActorSync::Pump();WorldActorSync::Pump();
 assert(bindings.at(7001).NamedRuntimeActor && position().X==800);
 host[0].RuntimeRigKey=111;host[0].Position.X=900;WorldActorSync::Pump();
 assert(position().X==800 && poses.empty());
 host[0].RuntimeRigKey=123;host[0].MaxHealth=host[0].Health=0;host[0].TypeKey=0;host[0].EntityKey=key;
 WorldActorSync::Pump();assert(position().X==800 && poses.empty());
 hasVitals=false;++joinGeneration;
 const unsigned previousHealth=health;
 WorldActorSync::Pump();WorldActorSync::Pump();
 assert(bindings.at(key).NamedRuntimeActor && position().X==900 && health==previousHealth);
 runtimeOnly=false;hasGateway=true;host[0].NamedRuntimeActor=false;host[0].RuntimeRigKey=0;
 host[0].Gateway=AmalurNet::GatewayState::Open;++joinGeneration;
 WorldActorSync::Pump();WorldActorSync::Pump();assert(gatewayOpen && gatewayChanges==1);
 WorldActorSync::Pump();assert(gatewayChanges==1);
 host[0].Gateway=AmalurNet::GatewayState::Closed;++host[0].Sequence;
 WorldActorSync::Pump();assert(!gatewayOpen && gatewayChanges==2);
 mode=NetworkManager::Mode::Host;
 WorldActorSync::Pump();fixtureNow+=101;WorldActorSync::Pump();
 assert(publishedActors.size()==1 && publishedActors[0].Gateway==AmalurNet::GatewayState::Closed);
 gatewayOpen=true;fixtureNow+=101;WorldActorSync::Pump();
 assert(publishedActors.size()==1 && publishedActors[0].Gateway==AmalurNet::GatewayState::Open);
 // With more actors than fit in a roster, include NPCs near the client.
 NetworkManager::PeerInfo peer{};
 peer.HasSnapshot=peer.HasTransform=peer.Connected=true;
 peer.Snapshot.SpaceKey=456;peer.Snapshot.DefinitionHandle=1;
 peer.Position.X=10000;peer.LastTransformMs=fixtureNow;peers={peer};
 std::vector<NetworkManager::WorldActorObservation> census;
 for(unsigned i=1;i<=241;++i) {
     NetworkManager::WorldActorObservation sample{};
     sample.EntityKey=i;sample.Position.X=i==241?10000.0f:float(i);
     census.push_back(sample);
 }
 auto select=[&](){bindings.clear();for(const auto& sample:census) bindings[sample.EntityKey]={0,2,true};SelectHostActors(census,456);};
 select();assert(bindings.size()==240 && bindings.count(241) && !bindings.count(240));
 peers[0].Snapshot.SpaceKey=789;select();assert(!bindings.count(241));
 peers[0].Snapshot.SpaceKey=456;peers[0].LastTransformMs=fixtureNow-1501;
 select();assert(!bindings.count(241));
 census.back().MaxHealth=100;select();assert(bindings.count(241));
 PackTests();
 puts("PASS production world application: immediate join alignment, smooth movement, teleport snap, pose publication, motion/health dispatch, roster removal, contention, stale/identity/player exclusion, same-world reconnect reset");
}
