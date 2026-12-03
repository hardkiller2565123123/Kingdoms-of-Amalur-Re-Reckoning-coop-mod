"""Execute the shared native actor-position setter with downstream services mocked."""
import hashlib,struct
from pathlib import Path
import pefile
from unicorn import Uc,UC_ARCH_X86,UC_MODE_32,UC_HOOK_CODE
from unicorn.x86_const import *
p=Path(r'D:/SteamLibrary/steamapps/common/Kingdoms of Amalur Re-Reckoning/koa.exe')
assert hashlib.sha256(p.read_bytes()).hexdigest()=='16a400f6e8fc10dbe446a9e57717de9fbe975ef17c004f4ca405e2e4e09cb314'
u=Uc(UC_ARCH_X86,UC_MODE_32);u.mem_map(0x400000,0x2000000);u.mem_write(0x400000,pefile.PE(str(p)).get_memory_mapped_image());u.mem_map(0x4000000,0x200000)
component,position,stack,stop=0x4000000,0x4001000,0x41ff000,0x4010000
calls=[]
def w(a,v):u.mem_write(a,struct.pack('<I',v))
def r(a):return struct.unpack('<I',u.mem_read(a,4))[0]
def ret(n,v=0):
 sp=u.reg_read(UC_X86_REG_ESP);u.reg_write(UC_X86_REG_EAX,v);u.reg_write(UC_X86_REG_EIP,r(sp));u.reg_write(UC_X86_REG_ESP,sp+4+n)
def hook(uc,a,n,_):
 sp,cx=u.reg_read(UC_X86_REG_ESP),u.reg_read(UC_X86_REG_ECX)
 if a==0xAC0A90:ret(4)
 elif a==0xF23ED0:assert cx==component and r(sp+4)==1;calls.append('dirty');ret(4)
 elif a==0xF3BCF0:assert cx==component;calls.append('rebuild');ret(0)
 elif a==0xF24EF0:w(cx+4,0);ret(8)
 elif a==0xF3BDB0:ret(0,1)
 elif a==0xC2D9F0:
  assert r(sp+4)==0x200004
  assert bytes(u.mem_read(r(sp+8),12))==bytes(u.mem_read(position,12))
  calls.append('spatial');ret(8)
u.hook_add(UC_HOOK_CODE,hook)
w(component+0x18,0x200004);w(component+0xb8,0xffffffff)
assert bytes(u.mem_read(0xF5DD50,7))==bytes.fromhex('83ec0c53555657')
for flag in [0,2]:
 w(component+0xc0,flag);u.mem_write(position,struct.pack('<4f',123,-45,67,1));w(stack,stop);w(stack+4,position)
 u.reg_write(UC_X86_REG_ESP,stack);u.reg_write(UC_X86_REG_ECX,component)
 u.emu_start(0xF5DD50,stop,count=1000)
 assert u.reg_read(UC_X86_REG_EIP)==stop and u.reg_read(UC_X86_REG_ESP)==stack+8
 assert bytes(u.mem_read(component+0x24,16))==bytes(u.mem_read(position,16))
 assert r(component+0xc0)&1
 if flag:assert bytes(u.mem_read(component+0x84,16))==bytes(u.mem_read(position,16))
assert calls==['dirty','rebuild','spatial']*2
print('PASS F5DD50: position copy, dirty/rebuild/spatial callbacks, cached position flag, RET 4; downstream physics/rendering mocked')
