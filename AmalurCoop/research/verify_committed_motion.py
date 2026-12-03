"""Read-only native transition/commit regression; no build or game launch."""
import hashlib, struct
from pathlib import Path
import pefile
from unicorn import Uc, UC_ARCH_X86, UC_MODE_32, UC_HOOK_CODE
from unicorn.x86_const import *
exe=Path(r'D:/SteamLibrary/steamapps/common/Kingdoms of Amalur Re-Reckoning/koa.exe')
assert hashlib.sha256(exe.read_bytes()).hexdigest()=='16a400f6e8fc10dbe446a9e57717de9fbe975ef17c004f4ca405e2e4e09cb314'
u=Uc(UC_ARCH_X86,UC_MODE_32);u.mem_map(0x400000,0x2000000);u.mem_write(0x400000,pefile.PE(str(exe)).get_memory_mapped_image());u.mem_map(0x4000000,0x400000)
controller=0x4000000;track=0x4001000;slots=0x4002000;node=0x4003000;rig=0x4004000;states=0x4005000;groups=0x4006000;clips=0x4007000;clip=0x4008000;oldgroups=0x4009000
stack=0x43ff000;stop=0x4030000;starts=[];freed=[]
def w(a,v):u.mem_write(a,struct.pack('<I',v&0xffffffff))
def r(a):return struct.unpack('<I',u.mem_read(a,4))[0]
def ret(v=0,n=0):
 sp=u.reg_read(UC_X86_REG_ESP);ra=r(sp);u.reg_write(UC_X86_REG_EAX,v);u.reg_write(UC_X86_REG_ESP,sp+4+n);u.reg_write(UC_X86_REG_EIP,ra)
def hook(uc,a,n,_):
 sp=u.reg_read(UC_X86_REG_ESP)
 if a==0xA71E80:assert r(sp+4)==27;ret(rig,8)
 elif a==0xCF80C0:ret(0,16)
 elif a==0xC87730:u.mem_write(u.reg_read(UC_X86_REG_ECX),bytes(0x34));ret()
 elif a==0xD1D030:
  desc=r(sp+12);starts.append((r(desc),r(desc+0x10),r(desc+0x14),r(desc+0x20)))
  assert r(sp+8)==0 # replay time offset
  ret(0,16)
 elif a in (0xD0FF50,0xCE77F0):ret(0,8)
 elif a==0xCBDC90:ret(0,4)
 elif a==0xAFE180:freed.append(r(sp+8));ret()
u.hook_add(UC_HOOK_CODE,hook)
def call(address,this,args):
 w(stack,stop)
 for i,v in enumerate(args):w(stack+4+i*4,v)
 u.reg_write(UC_X86_REG_ESP,stack);u.reg_write(UC_X86_REG_ECX,this)
 try: u.emu_start(address,stop,count=10000)
 except Exception:
  print("Native failure at",hex(u.reg_read(UC_X86_REG_EIP)));raise
 assert u.reg_read(UC_X86_REG_EIP)==stop
 assert u.reg_read(UC_X86_REG_ESP)==stack+4+4*len(args)
 return u.reg_read(UC_X86_REG_EAX)
w(controller+0x60,track);w(controller+0x64,1);w(controller+0xa4,27)
w(controller+0x28,clips);w(controller+0x2c,1);w(clips,clip)
w(clip+0x5c,77);w(clip+0x80,8) # an unfinished looping idle
w(track+0x38,groups);w(track+0x3c,1);w(groups,77)
w(track+8,slots);w(track+0xc,4);w(track+0x18,2);w(track+0x1c,3);w(track+0x20,1);w(track+0x24,1)
w(slots+8,node);w(slots,0xdeadbeef) # head is deliberately not slot zero
w(rig+0x78,0x400a000);w(rig+0x14,0x400b000);w(rig+4,2);w(rig+8,states);u.mem_write(states+0x2c+0x28,b'\x01')
w(node+0x38,1);w(node+0x3c,-1)
assert call(0xCD12D0,track,[16,rig,controller+0x14,0])==0xffffffff
assert r(track+0x20)==1 and not starts
print('PASS reproduction: loop plus missing transition scratch strands queued state behind native gate')
# Native explicit consume path must pop the real head and preserve descriptor.
w(controller+0x80,oldgroups);w(controller+0x88,4)
w(node+4,6);w(node+0x2c,31);w(node+8,2)
for off in (0xc,0x10,0x14):w(node+off,-1)
w(node+0x18,0x3f800000);w(node+0x28,0x3fa00000)
assert bytes(u.mem_read(0xD405C0,8))==bytes.fromhex('81eca40000005355')
assert bytes(u.mem_read(0xD42A50,9))==bytes.fromhex('8b4424048bd06bd25c')
call(0xD42A50,controller,[0,0,0])
assert r(track+0x20)==0 and r(track+0x18)==3
assert starts==[(31,6,2,0x3fa00000)] and freed==[node]
print('PASS native D42A50 -> D405C0: RET 0Ch/10h, head consumed, selected clip started once, node freed')
call(0xD42A50,controller,[0,0,0])
assert len(starts)==1 and freed==[node]
print('PASS empty queue does not start or free another clip')
