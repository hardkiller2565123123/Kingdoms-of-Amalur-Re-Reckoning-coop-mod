"""Read-only deferred native despawn queue ABI test."""
import hashlib,struct
from pathlib import Path
import pefile
from unicorn import Uc,UC_ARCH_X86,UC_MODE_32,UC_HOOK_CODE
from unicorn.x86_const import *
p=Path(r'D:/SteamLibrary/steamapps/common/Kingdoms of Amalur Re-Reckoning/koa.exe')
assert hashlib.sha256(p.read_bytes()).hexdigest()=='16a400f6e8fc10dbe446a9e57717de9fbe975ef17c004f4ca405e2e4e09cb314'
u=Uc(UC_ARCH_X86,UC_MODE_32);u.mem_map(0x400000,0x2000000);u.mem_write(0x400000,pefile.PE(str(p)).get_memory_mapped_image());u.mem_map(0x4000000,0x200000)
registry=0x4000000;actor=0x4001000;queue=0x4002000;stack=0x41ff000;stop=0x4010000;handle=0x00200004
def w(a,v):u.mem_write(a,struct.pack('<I',v))
def r(a):return struct.unpack('<I',u.mem_read(a,4))[0]
def hook(uc,a,n,_):
 if a==0xF23C10:
  sp=u.reg_read(UC_X86_REG_ESP);assert u.reg_read(UC_X86_REG_ECX)==registry
  u.reg_write(UC_X86_REG_EAX,actor if r(sp+4)==handle else 0)
  u.reg_write(UC_X86_REG_EIP,r(sp));u.reg_write(UC_X86_REG_ESP,sp+8)
 if a==0xF321DE:raise AssertionError('Immediate destruction path must never execute')
u.hook_add(UC_HOOK_CODE,hook)
w(registry+0x34,queue);w(registry+0x3c,4)
def call(h):
 w(stack,stop);w(stack+4,h);w(stack+8,1)
 u.reg_write(UC_X86_REG_ESP,stack);u.reg_write(UC_X86_REG_ECX,registry)
 u.emu_start(0xF32170,stop,count=1000)
 assert u.reg_read(UC_X86_REG_EIP)==stop and u.reg_read(UC_X86_REG_ESP)==stack+12
assert bytes(u.mem_read(0xF32170,8))==bytes.fromhex('538b5c2408565753')
call(handle);assert r(queue)==handle and r(registry+0x38)==1
call(handle);assert r(registry+0x38)==1
call(handle+1);assert r(registry+0x38)==1
print('PASS F32170 RET 8: deferred removal queued once, duplicate suppressed, missing identity ignored; no immediate destructor')
