"""Native behavior-update ABI and queue cancellation; engine services mocked.

This does not execute the C++ hooks or validate live NPC authority.
"""
import hashlib
import struct
from pathlib import Path
import pefile
from unicorn import Uc, UC_ARCH_X86, UC_MODE_32, UC_HOOK_CODE
from unicorn.x86_const import *

exe = Path(r'D:/SteamLibrary/steamapps/common/Kingdoms of Amalur Re-Reckoning/koa.exe')
assert hashlib.sha256(exe.read_bytes()).hexdigest() == '16a400f6e8fc10dbe446a9e57717de9fbe975ef17c004f4ca405e2e4e09cb314'
u = Uc(UC_ARCH_X86, UC_MODE_32)
u.mem_map(0x400000, 0x2000000)
u.mem_write(0x400000, pefile.PE(str(exe)).get_memory_mapped_image())
u.mem_map(0x4000000, 0x200000)
part, queue, slots, node = 0x4000000, 0x4001000, 0x4002000, 0x4003000
manager, vtable, callback, release = 0x4004000, 0x4005000, 0x4010000, 0x4010100
clip, descriptor, cliplist = 0x4006000, 0x4007000, 0x4008000
stack, stop = 0x41ff000, 0x4011000
calls = []

def w(a, v): u.mem_write(a, struct.pack('<I', v & 0xffffffff))
def r(a): return struct.unpack('<I', u.mem_read(a, 4))[0]
def ret(n=0, value=0):
    sp = u.reg_read(UC_X86_REG_ESP)
    u.reg_write(UC_X86_REG_EAX, value)
    u.reg_write(UC_X86_REG_EIP, r(sp))
    u.reg_write(UC_X86_REG_ESP, sp + 4 + n)

def hook(uc, address, size, data):
    sp, cx = u.reg_read(UC_X86_REG_ESP), u.reg_read(UC_X86_REG_ECX)
    if address == 0xF23ED0:
        assert cx == part
        calls.append(('schedule', r(sp + 4)))
        ret(4)
    elif address == 0xE75270:
        assert cx == part + 0x3c and r(sp + 4) == 0x200004
        calls.append(('condition', r(sp + 4)))
        ret(4, 1)
    elif address == callback:
        assert cx == 0x12345678
        calls.append(('callback', cx))
        ret()
    elif address == release:
        assert cx == manager
        calls.append(('release', r(sp + 4)))
        ret(4)
    elif address == 0xAFE180:
        assert r(sp + 4) == 0x1f and r(sp + 8) == node
        calls.append(('free', node))
        ret()
    elif address == 0xAFDF70:
        assert r(sp + 4) == 0x1f and r(sp + 8) == 0x84
        ret(value=clip)
    elif address == 0xCF1760:
        assert cx == clip
        ret()
    elif address == 0xD0F380:
        assert cx == clip and r(sp + 4) == descriptor
        calls.append(('clipStart', r(sp + 8)))
        ret(8, 1)
    elif address == 0xD3EC40:
        assert cx == part + 0x44, 'controller must be embedded, not dereferenced'
        calls.append(('embeddedController', cx))
        ret(52, 1)

u.hook_add(UC_HOOK_CODE, hook)
def call(address, this, args=()):
    w(stack, stop)
    for i, value in enumerate(args): w(stack + 4 + i * 4, value)
    u.reg_write(UC_X86_REG_ESP, stack)
    u.reg_write(UC_X86_REG_ECX, this)
    u.emu_start(address, stop, count=10000)
    assert u.reg_read(UC_X86_REG_EIP) == stop
    assert u.reg_read(UC_X86_REG_ESP) == stack + 4 + len(args) * 4

assert r(0x1756D24 + 0x34) == 0xF248B0
assert bytes(u.mem_read(0xF248B0, 6)) == bytes.fromhex('565733ff8bf1')
w(part + 0x18, 0x200004)
call(0xF248B0, part, [0x1234])
assert calls == [('schedule', 250)]
u.mem_write(part + 0xda, b'\x01')
call(0xF248B0, part, [0x5678])
assert calls[-2:] == [('condition', 0x200004), ('schedule', 2000)]
print('PASS PartBehavior vtable+34 -> F248B0: actor owner, schedule paths, RET 4')

calls.clear()
w(0x19F4D50, manager); w(manager, vtable); w(vtable + 0xa8, release)
w(queue + 4, slots); w(queue + 8, 4); w(queue + 0x14, 3); w(queue + 0x1c, 1)
w(slots + 12, node); w(node + 0x30, 21); w(node + 0x34, 22)
w(node + 0x60, 0x12345678); w(node + 0x64, callback)
u.mem_write(queue + 0x20, b'\x03')
assert bytes(u.mem_read(0xCE6910, 7)) == bytes.fromhex('53578bf933db56')
call(0xCE6910, queue)
assert r(queue + 0x1c) == 0 and r(queue + 0x14) == 0
assert u.mem_read(queue + 0x20, 1) == b'\x00'
assert calls == [('callback', 0x12345678), ('release', 22), ('release', 21), ('free', node)]
call(0xCE6910, queue)
assert len(calls) == 4
print('PASS CE6910: queue wrap, callback, both resource releases, one free, empty clear is idempotent')

# D405C0 passes controller+14 as D1D030's this. Its +10 is the
# controller's +24 clock. Verify native addition of a negative elapsed age,
# including 32-bit wrap; stop after the real call into clip initialization.
for current, elapsed in ((10000, 300), (20, 100), (0xfffffff0, 4000)):
    calls.clear(); w(cliplist + 0x10, current); w(stack, stop)
    for i, value in enumerate((0, -elapsed, descriptor, 0)): w(stack + 4 + 4*i, value)
    u.reg_write(UC_X86_REG_ESP, stack); u.reg_write(UC_X86_REG_ECX, cliplist)
    u.emu_start(0xD1D030, 0xD1D08D, count=1000)
    assert u.reg_read(UC_X86_REG_EIP) == 0xD1D08D
    assert calls == [('clipStart', (current-elapsed) & 0xffffffff)]
print('PASS D1D030: native clip clock plus negative elapsed age, including unsigned wrap; allocator/clip initialization mocked')

calls.clear()
w(part + 0x44, 0xdeadbeef) # old NPC lookup incorrectly used this as a pointer
call(0xD3FC20, part, [0] * 13)
assert calls == [('embeddedController', part + 0x44)]
print('PASS D3FC20 -> D3EC40 passes entry+44, not [entry+44], RET 34h')
