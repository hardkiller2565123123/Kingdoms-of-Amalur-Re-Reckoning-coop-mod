"""Native get_actor_name mapping fixture; script VM services are mocked."""
import hashlib, struct
from pathlib import Path
import pefile
from unicorn import Uc, UC_ARCH_X86, UC_MODE_32, UC_HOOK_CODE
from unicorn.x86_const import *
p = Path(r'D:/SteamLibrary/steamapps/common/Kingdoms of Amalur Re-Reckoning/koa.exe')
assert hashlib.sha256(p.read_bytes()).hexdigest() == '16a400f6e8fc10dbe446a9e57717de9fbe975ef17c004f4ca405e2e4e09cb314'
u = Uc(UC_ARCH_X86, UC_MODE_32)
u.mem_map(0x400000, 0x2000000); u.mem_write(0x400000, pefile.PE(str(p)).get_memory_mapped_image())
u.mem_map(0x4000000, 0x200000)
root, actor, lua, vm = 0x4000000, 0x4004000, 0x4005000, 0x4006000
stack, stop, handle, name = 0x41ff000, 0x4010000, 0x200004, 0xF1234567
active = True
observed = []
def w(a, v): u.mem_write(a, struct.pack('<I', v))
def r(a): return struct.unpack('<I', u.mem_read(a, 4))[0]
def ret(pop, value=0):
 sp=u.reg_read(UC_X86_REG_ESP);u.reg_write(UC_X86_REG_EAX,value)
 u.reg_write(UC_X86_REG_EIP,r(sp));u.reg_write(UC_X86_REG_ESP,sp+4+pop)
def hook(uc,a,n,_):
 sp,cx=u.reg_read(UC_X86_REG_ESP),u.reg_read(UC_X86_REG_ECX)
 if a in (0xAA0850,0x10A9210,0xAF0570,0xAA1E60,0xAF2060): ret(0)
 elif a==0xE5F770:
  out=r(sp+4);assert r(sp+8)==lua;w(out,handle);ret(0,out)
 elif a==0xF23C10:
  assert cx==root+0x2238 and r(sp+4)==handle;ret(4,actor)
 elif a==0xAAEBA0:
  value=r(sp+4)
  # Execute AA1A30 itself: typed script value stores raw actor name at +18,
  # type enum (0x2f + 0x13) at +20.
  observed.append((r(value+0x18),r(value+0x20)));ret(4,1)
u.hook_add(UC_HOOK_CODE,hook)
w(0x19FEC38,root);w(lua+0x50,vm);w(actor+0x30,name)
for active in (True,False):
 w(actor+0x10c,int(active));w(stack,stop);w(stack+4,lua)
 u.reg_write(UC_X86_REG_ESP,stack);u.emu_start(0xE790A0,stop,count=1000)
 assert u.reg_read(UC_X86_REG_EIP)==stop and u.reg_read(UC_X86_REG_ESP)==stack+4
 assert observed[-1]==(name if active else 0,0x42)
print('PASS native E790A0/AA1A30: active actor +30 exposed as script name, inactive -> zero; cross-instance uniqueness NOT established')
