"""Compile actual hook bodies with mocked engine reads; no game process/UI."""
from pathlib import Path
import subprocess
r=Path(__file__).resolve().parents[1]
build=r/'build/tests'; build.mkdir(parents=True,exist_ok=True)
def section(file,start,end):
 s=(r/file).read_text(); return s[s.index(start):s.index(end,s.index(start))]
common=r'''#include <atomic>
#include <mutex>
#include <map>
#include <cstdint>
#include <cstring>
#include <cassert>
#include <thread>
#include <iostream>
#include <Windows.h>
namespace NetworkManager { enum class Mode {Client,Host}; Mode mode=Mode::Client; Mode GetMode(){return mode;} }
namespace PositionTracker {unsigned handle=1; unsigned GetObjectHandle(){return handle;} uintptr_t GetRuntimeObject(){return 1;} }
namespace EngineRuntime {
 uintptr_t object=10; unsigned space=12;
 uintptr_t ResolveActorHandle(unsigned){return object;}
 bool IsActiveObject(uintptr_t){return true;}
 uintptr_t GetComponent(uintptr_t,unsigned type,bool){return type;}
 unsigned GetActorDefinitionHandle(uintptr_t){return space;}
 bool Read(uintptr_t,unsigned& v){v=12;return true;}
}
ULONGLONG tick=100;
#define GetTickCount64() tick
'''
authority=r'''
namespace AuthorityTest {
thread_local bool g_applyingRemoteMotion=false;
std::atomic<unsigned> g_worldBehaviorHeld{0}, g_worldMovementHeld{0}, movement{0}, scheduled{0}, original{0};
uintptr_t WorldController(uintptr_t){return 44;}
bool SafeRead(uintptr_t,unsigned& v){v=2;return true;}
void __fastcall Schedule(void*,void*,std::uint32_t delay){assert(delay==250);++scheduled;}
uintptr_t RuntimeAddress(uintptr_t a){assert(a==0xF23ED0);return reinterpret_cast<uintptr_t>(&Schedule);}
void Original(void*,std::uint32_t){++original;}
auto oBehaviorUpdate=&Original;
void Movement(void*,std::uint32_t){++movement;}
auto oMovementUpdate=&Movement;
'''
authority+=section('src/visual/MotionReplication.cpp','    struct AuthorityLease','    thread_local bool g_discardingWorldQueue')
authority+=section('src/visual/MotionReplication.cpp','    bool WorldControlled(','    bool DiscardLocalWorldQueue')
authority+=r'''
void test(){
 g_authority[44]={10,2,12,100};
 assert(WorldControlled(44));
 std::thread worker([]{assert(WorldControlled(44)); hBehaviorUpdate(reinterpret_cast<void*>(14),nullptr,0);});worker.join();
 assert(scheduled==1 && original==0 && g_worldBehaviorHeld==1);
 std::thread mover([]{hMovementUpdate(reinterpret_cast<void*>(14),nullptr,0);});mover.join();
 assert(scheduled==2 && movement==0 && g_worldMovementHeld==1);
 tick=1601;hBehaviorUpdate(reinterpret_cast<void*>(14),nullptr,0);assert(original==1);
 hMovementUpdate(reinterpret_cast<void*>(14),nullptr,0);assert(movement==1);tick=100;
 PositionTracker::handle=2;assert(!WorldControlled(44));PositionTracker::handle=1;
 EngineRuntime::object=11;assert(!WorldControlled(44));EngineRuntime::object=10;
 EngineRuntime::space=13;assert(!WorldControlled(44));EngineRuntime::space=12;
 g_applyingRemoteMotion=true;assert(!WorldControlled(44));g_applyingRemoteMotion=false;
 NetworkManager::mode=NetworkManager::Mode::Host;assert(!WorldControlled(44));NetworkManager::mode=NetworkManager::Mode::Client;
 DropAuthority(44);assert(!WorldControlled(44));
 std::cout<<"PASS actual AI and movement hooks: worker-thread authority, 250ms reschedule, expiry resumes native AI, local/identity/space/mode/replay guards\n";
}
}
'''
render=r'''
namespace RenderTest {
'''
render+=section('src/world/WorldActorSync.cpp','    struct RenderLease','    std::map<std::uint32_t, ULONGLONG> retryAfter')
render+='std::atomic<unsigned> renderCorrections{0};\n'
render+=section('src/world/WorldActorSync.cpp','    uintptr_t PrepareRenderMatrix(','    void Pump()')
render+=r'''
void test(){
 RenderLease lease{};lease.Object=10;lease.Transform=6;lease.Handle=2;lease.LocalSpace=12;lease.Received=100;
 for(unsigned i=0;i<48;++i)lease.Matrix[i]=static_cast<unsigned char>(i);
 renderLeases[7]=lease;
 auto check=[](){auto p=PrepareRenderMatrix(7);assert(p);for(unsigned i=0;i<48;++i)assert(reinterpret_cast<unsigned char*>(p)[i]==i);};
 check();std::thread worker(check);worker.join();
 auto p=PrepareRenderMatrix(7);renderLeases[7].Matrix[0]=99;assert(*reinterpret_cast<unsigned char*>(p)==0);
 tick=1601;assert(!PrepareRenderMatrix(7));tick=100;
 PositionTracker::handle=2;assert(!PrepareRenderMatrix(7));PositionTracker::handle=1;
 EngineRuntime::object=11;assert(!PrepareRenderMatrix(7));EngineRuntime::object=10;
 EngineRuntime::space=13;assert(!PrepareRenderMatrix(7));EngineRuntime::space=12;
 EraseRenderLease(7);assert(!PrepareRenderMatrix(7));
 renderLeases[7]=lease;ClearRenderLeases();assert(!PrepareRenderMatrix(7));
 std::cout<<"PASS actual NPC render callback: worker thread, copied lifetime, stale/local/reused/space guards, removal/clear\n";
}
}
int main(){AuthorityTest::test();RenderTest::test();}
'''
(build/'AuthorityHooks.cpp').write_text(common+authority+render)
vswhere=Path('C:/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe')
roots=subprocess.run([str(vswhere),'-all','-prerelease','-products','*','-property','installationPath'],capture_output=True,text=True,check=True).stdout.split('\n')
vs=next(p for p in (Path(r.strip())/'VC/Auxiliary/Build/vcvars32.bat' for r in roots if r.strip()) if p.exists())
cmd=build/'run_authority.cmd'
cmd.write_text('@echo off\ncall "'+str(vs)+'" >nul\ncl /nologo /std:c++17 /EHsc AuthorityHooks.cpp /Fe:AuthorityHooks.exe\nif errorlevel 1 exit /b 1\n.\\AuthorityHooks.exe\n')
subprocess.run(['cmd','/c',str(cmd)],cwd=build,check=True)
