"""Read-only native get_actor_space ABI fixture; resource services are mocked."""
import hashlib, struct
from pathlib import Path
import pefile
from unicorn import Uc, UC_ARCH_X86, UC_MODE_32, UC_HOOK_CODE
from unicorn.x86_const import *
p = Path(r'D:/SteamLibrary/steamapps/common/Kingdoms of Amalur Re-Reckoning/koa.exe')
assert hashlib.sha256(p.read_bytes()).hexdigest() == '16a400f6e8fc10dbe446a9e57717de9fbe975ef17c004f4ca405e2e4e09cb314'
u = Uc(UC_ARCH_X86, UC_MODE_32)
u.mem_map(0x400000, 0x2000000)
u.mem_write(0x400000, pefile.PE(str(p)).get_memory_mapped_image())
u.mem_map(0x4000000, 0x200000)
root, actor, component, output = 0x4000000, 0x4004000, 0x4005000, 0x4006000
stack, stop, handle = 0x41ff000, 0x4010000, 0x200004
stable_key = 0xF1234567
space_handle = 12
active = True
present = True
lookups = 0
def w(a, v): u.mem_write(a, struct.pack('<I', v))
def r(a): return struct.unpack('<I', u.mem_read(a, 4))[0]
def ret(pop, value=0):
    sp = u.reg_read(UC_X86_REG_ESP)
    u.reg_write(UC_X86_REG_EAX, value)
    u.reg_write(UC_X86_REG_EIP, r(sp))
    u.reg_write(UC_X86_REG_ESP, sp + 4 + pop)
def hook(uc, a, n, _):
    global lookups
    sp, cx = u.reg_read(UC_X86_REG_ESP), u.reg_read(UC_X86_REG_ECX)
    if a == 0xF24EF0:
        assert r(sp+4) == handle and r(sp+8) == 6
        w(cx+4, component if present else 0); ret(8)
    elif a == 0xF23C10:
        assert cx == root+0x2238 and r(sp+4) == handle
        ret(4, actor)
    elif a == 0xA6FE10:
        assert bytes(u.mem_read(cx, 3)) == struct.pack('<HB', space_handle, 0x32)
        lookups += 1; ret(0, stable_key)
    elif a in (0xA6C280, 0xEF71B0): ret(0)
u.hook_add(UC_HOOK_CODE, hook)
w(0x19FEC38, root); w(component+0x18, handle)
assert bytes(u.mem_read(0xE76AF0, 7)) == bytes.fromhex('83ec108b442418')
for space_handle, active, present in [(12, True, True), (87, True, True), (87, False, True), (87, True, False)]:
    w(actor+0xEC, space_handle); w(component+0x20, int(active)); w(output, 0xDEADBEEF)
    w(stack, stop); w(stack+4, output); w(stack+8, handle)
    u.reg_write(UC_X86_REG_ESP, stack); u.reg_write(UC_X86_REG_ECX, 0)
    u.emu_start(0xE76AF0, stop, count=1000)
    assert u.reg_read(UC_X86_REG_EIP) == stop and u.reg_read(UC_X86_REG_ESP) == stack+12
    assert u.reg_read(UC_X86_REG_EAX) == output
    assert r(output) == (stable_key if active and present else 0)
assert lookups == 2
print('PASS native E76AF0/F23EA0: RET 8, C6 owner lookup, category 0x32 key conversion, inactive/missing component -> zero')
