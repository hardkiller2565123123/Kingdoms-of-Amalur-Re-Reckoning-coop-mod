"""Native health mutation research. No game writes or C++ build.

Executes E397D0/F8FED0; script-value/event/component services are mocked.
Death cases stop before death handling: they do not validate corpse/loot logic.
"""
import hashlib
import struct
from pathlib import Path
import pefile
from unicorn import Uc, UC_ARCH_X86, UC_MODE_32, UC_HOOK_CODE
from unicorn.x86_const import *

exe = Path('D:/SteamLibrary/steamapps/common/Kingdoms of Amalur Re-Reckoning/koa.exe')
assert hashlib.sha256(exe.read_bytes()).hexdigest() == '16a400f6e8fc10dbe446a9e57717de9fbe975ef17c004f4ca405e2e4e09cb314'
u = Uc(UC_ARCH_X86, UC_MODE_32)
u.mem_map(0x400000, 0x2000000)
u.mem_write(0x400000, pefile.PE(str(exe)).get_memory_mapped_image())
assert bytes(u.mem_read(0xE397D5, 10)) == bytes.fromhex('83ec08f6807d10000003')
u.mem_map(0x4000000, 0x20000)
world, part, threshold = 0x4000000, 0x4004000, 0x4005000
stack, stop, handle = 0x401f000, 0x4010000, 0x200004
events, damage, scheduled = [], [], []
present, reached_death = True, False

def w(a, v): u.mem_write(a, struct.pack('<I', v & 0xffffffff))
def r(a): return struct.unpack('<I', u.mem_read(a, 4))[0]
def ret(pop=0, value=0):
    sp = u.reg_read(UC_X86_REG_ESP)
    u.reg_write(UC_X86_REG_EAX, value & 0xffffffff)
    u.reg_write(UC_X86_REG_EIP, r(sp))
    u.reg_write(UC_X86_REG_ESP, sp + 4 + pop)

def hook(uc, address, size, data):
    global reached_death
    sp, cx = u.reg_read(UC_X86_REG_ESP), u.reg_read(UC_X86_REG_ECX)
    if address == 0xF24EF0:
        assert r(sp + 4) == handle
        w(cx + 4, part if present and r(sp + 8) == 1 else 0); ret(8)
    elif address in (0xAA1880, 0xAA18E0, 0xAA57D0):
        w(cx, r(sp + 4)); ret(4, cx)
    elif address in (0xAF0570, 0xAA1E40, 0xAA1E60, 0xAF2060, 0xEF71B0): ret()
    elif address == 0xDF6EF0:
        assert cx == part and r(sp + 4) == 0
        events.append((r(r(sp + 8)), r(r(sp + 12)), r(r(sp + 16))))
        ret(52)
    elif address == 0xF23ED0:
        assert cx == part; scheduled.append(r(sp + 4)); ret(4)
    elif address == 0xF6CA70:
        assert cx == part; damage.append(struct.unpack('<i', u.mem_read(sp + 4, 4))[0]); ret(4)
    elif address == 0xF9035C:
        reached_death = True; u.emu_stop()

u.hook_add(UC_HOOK_CODE, hook)
w(0x19FE9C4, world)
u.mem_write(threshold, struct.pack('<f', 0.25))
# Mock the threshold getter's x87 float return, not health arithmetic.
u.mem_write(0xDB3F70, b'\xd9\x05' + struct.pack('<I', threshold) + b'\xc3')

def run(hp, maximum, delta, notify, wrapper=False, active=True, available=True):
    global present, reached_death
    present, reached_death = available, False
    events.clear(); damage.clear(); scheduled.clear()
    u.mem_write(part, bytes(0x200))
    w(part + 0x18, handle); w(part + 0x20, int(active))
    w(part + 0x48, hp); w(part + 0x4c, maximum)
    w(part + 0x98, 0); w(part + 0xf8, 0x12)
    w(stack, stop); w(stack + 4, handle if wrapper else delta)
    w(stack + 8, delta if wrapper else int(notify))
    u.reg_write(UC_X86_REG_ESP, stack); u.reg_write(UC_X86_REG_ECX, part)
    u.emu_start(0xE397D0 if wrapper else 0xF8FED0, stop, count=10000)
    if not reached_death:
        assert u.reg_read(UC_X86_REG_EIP) == stop
        assert u.reg_read(UC_X86_REG_ESP) == stack + 12  # RET 8
    return r(part + 0x48)

for hp, maximum, delta, expected in [(50,100,10,60),(50,100,100,100),(50,100,-10,40),(1,0,5,1),
    (1,0x7fffffff,0x7ffffffe,0x7fffffff),(0x7fffffff,0x7fffffff,-0x7ffffffe,1)]:
    for notify in (False, True):
        assert run(hp, maximum, delta, notify) == expected
        assert not reached_death
        assert events == ([(handle, hp, expected)] if notify else [])
        assert damage == ([delta] if delta < 0 else [])
assert run(50,100,-10,True,wrapper=True) == 40 and events == [(handle,50,40)]
for active, available in [(False,True),(True,False)]:
    assert run(50,100,-10,True,wrapper=True,active=active,available=available) == 50
    assert not events and not damage
for gate in (1, 2, 3):
    u.mem_write(world + 0x107d, bytes([gate]))
    assert run(50,100,-10,True,wrapper=True) == 50 and not events and not damage
u.mem_write(world + 0x107d, b'\x00')
for notify in (False, True):
    assert run(50,100,-100,notify) == 0 and reached_death
    assert events == ([(handle,50,0)] if notify else [])
print('PASS native health delta/clamp, notification arguments, negative-damage bookkeeping, wrapper activity checks and RET 8')
print('PASS zero-health transition reaches death logic even with notification flag false; death handling not executed')
