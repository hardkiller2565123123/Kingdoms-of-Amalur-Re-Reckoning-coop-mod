"""Read-only native persistent-key and health fixtures; no game process writes."""
import hashlib, struct
from pathlib import Path
import pefile
from unicorn import Uc, UC_ARCH_X86, UC_MODE_32, UC_HOOK_CODE
from unicorn.x86_const import *
p=Path(r'D:/SteamLibrary/steamapps/common/Kingdoms of Amalur Re-Reckoning/koa.exe')
assert hashlib.sha256(p.read_bytes()).hexdigest()=='16a400f6e8fc10dbe446a9e57717de9fbe975ef17c004f4ca405e2e4e09cb314'
u=Uc(UC_ARCH_X86,UC_MODE_32);u.mem_map(0x400000,0x2000000)
u.mem_write(0x400000,pefile.PE(str(p)).get_memory_mapped_image());u.mem_map(0x4000000,0x400000)
world,root,record,actor,c1=0x4000000,0x4010000,0x4020000,0x4021000,0x4022000
manager=world+0x3994;entries,keys,indices=0x4023000,0x4024000,0x4025000
stack,stop,out=0x43ff000,0x4030000,0x4031000
key,index,handle=0x12345678,12,0x200004
present=True
refs=[]
def w(a,v):u.mem_write(a,struct.pack('<I',v & 0xffffffff))
def r(a):return struct.unpack('<I',u.mem_read(a,4))[0]
def ret(pop,value=0):
 sp=u.reg_read(UC_X86_REG_ESP);u.reg_write(UC_X86_REG_EAX,value & 0xffffffff)
 u.reg_write(UC_X86_REG_EIP,r(sp));u.reg_write(UC_X86_REG_ESP,sp+4+pop)
def hook(uc,a,n,_):
 sp,cx=u.reg_read(UC_X86_REG_ESP),u.reg_read(UC_X86_REG_ECX)
 if a==0xA6D5F0:
  # Only the hash-table probe is mocked. A70B80 performs slot->index lookup.
  ret(0,3 if r(r(sp+16))==key else -1)
 elif a==0x4032000:refs.append('retain');assert r(sp+4)==index;ret(4)
 elif a==0x4032010:refs.append('release');assert r(sp+4)==index;ret(4)
 elif a==0xF32340:assert cx==root+0x2238;ret(4,int(r(sp+4)==handle and present))
 elif a==0xF23C10:assert r(sp+4)==handle;ret(4,actor)
 elif a==0xF24EF0:
  assert r(sp+4)==handle and r(sp+8)==1;w(cx+4,c1 if present else 0);ret(8)
 elif a==0xEF71B0:ret(0)
u.hook_add(UC_HOOK_CODE,hook)
w(0x19FE9C4,world);w(0x19FEC38,root);w(0x19F4DF0,manager)
w(manager,0x4033000);w(0x4033000+0xa4,0x4032000);w(0x4033000+0xa8,0x4032010)
w(manager+0x18,entries);w(manager+0x58,indices);w(manager+0x6c,keys)
w(record+0x50,handle)
def call(a,args):
 w(stack,stop)
 for i,v in enumerate(args):w(stack+4+i*4,v)
 u.reg_write(UC_X86_REG_ESP,stack);u.reg_write(UC_X86_REG_ECX,0)
 u.emu_start(a,stop,count=2000)
 assert u.reg_read(UC_X86_REG_EIP)==stop and u.reg_read(UC_X86_REG_ESP)==stack+4+len(args)*4
 return u.reg_read(UC_X86_REG_EAX)
# Same authored key resolves to the correct actor despite different local indices.
for index in (12,87):
 w(indices+3*4,index);w(entries+index*4,record);w(keys+index*4,key);w(out+4,key)
 call(0xE53470,[out,out+4]);assert r(out)==handle
assert refs==['retain','release']*2
w(out+4,key+1);call(0xE53470,[out,out+4]);assert r(out)==0
present=False;w(out+4,key);call(0xE53470,[out,out+4]);assert r(out)==0
print('PASS native E53470/A70B80/A6DFB0/E331F0: key->record->live actor, differing indices, absent key/actor, balanced references and RET cleanup')
present=True;w(actor+0x10c,1);w(c1+0x20,1)
for hp,maximum,expected in [(73,100,100),(0,100,100),(1,0,1),(0,-3,1)]:
 w(c1+0x48,hp);w(c1+0x4c,maximum)
 assert call(0xE390F0,[handle])==hp
 assert call(0xE39540,[handle])==expected
w(c1+0x20,0);assert call(0xE390F0,[handle])==0 and call(0xE39540,[handle])==0
present=False;assert call(0xE390F0,[handle])==0 and call(0xE39540,[handle])==0
print('PASS native E390F0/E39540: integer health +48, signed max +4C clamped to 1, inactive/missing C1 -> zero, RET 4')

